/*
 * garnet_recover_pure.h — Pure freestanding C11 helpers for GarnetRecover.efi.
 *
 * Keeps all NVRAM GUIDs, boot-args token stripping/appending, bounds checks,
 * and UEFI menu key decoding testable on the host under ASan/UBSan.
 */
#ifndef GARNET_RECOVER_PURE_H
#define GARNET_RECOVER_PURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GARNET_BOOT_ARGS_MAX 1023u
#define GARNET_BOOT_ARGS_BUF_SIZE (GARNET_BOOT_ARGS_MAX + 1u)

// Keep GarnetPCIBarCompat.kext active so Full-BAR (16 GiB BAR0) hosts do not hang at PCI configuration.
#define GARNET_DISABLE_BOOT_ARGS "garnet=0 garnet-aux=0"
// Emergency macOS Safe Mode (-x) bypasses AuxiliaryKernelExtensions.kc before OSKext::__start runs.
#define GARNET_SAFE_MODE_BOOT_ARGS "-x garnet=0 garnet-aux=0"
#define GARNET_RECOVER_ACTION_UNINSTALL "uninstall"
#define GARNET_WATCHDOG_VAR_NAME "GarnetBootWatchdog"
#define GARNET_ESP_STATUS_VAR_NAME "GarnetRecoverEspStatus"

#define GARNET_ESP_STATUS_RESTORED "restored"
#define GARNET_ESP_STATUS_SKIPPED_NO_BACKUP "skipped-no-backup"
#define GARNET_ESP_STATUS_SKIPPED_INVALID_BACKUP "skipped-invalid-backup"
#define GARNET_ESP_STATUS_SKIPPED_VAULTED "skipped-vaulted"
#define GARNET_ESP_STATUS_ERROR "error"

#define GARNET_PLIST_MIN_BYTES 64u
#define GARNET_PLIST_MAX_BYTES (4u * 1024u * 1024u)
#define GARNET_SMALL_BAR_PATCH_SLACK_BYTES 256u

/* Apple Boot GUID: 7C436110-AB2A-4BBB-A880-FE41995C9F82 */
#define GARNET_APPLE_BOOT_GUID_INIT \
    { 0x7C436110u, 0xAB2Au, 0x4BBBu, { 0xA8u, 0x80u, 0xFEu, 0x41u, 0x99u, 0x5Cu, 0x9Fu, 0x82u } }

/* Garnet Vendor GUID: 6E727447-6172-4E65-9452-65636F766572 */
#define GARNET_VENDOR_GUID_INIT \
    { 0x6E727447u, 0x6172u, 0x4E65u, { 0x94u, 0x52u, 0x65u, 0x63u, 0x6Fu, 0x76u, 0x65u, 0x72u } }

#define GARNET_EFI_SCAN_ESC 0x0017u

typedef enum garnet_recover_choice {
    GARNET_MENU_IGNORE = 0,
    GARNET_MENU_SAFE_BOOT_ONCE = 1,
    GARNET_MENU_SAFE_BOOT_UNINSTALL = 2,
    GARNET_MENU_CANCEL = 3,
    GARNET_MENU_SAFE_MODE_NO_AUXKC = 4,
    GARNET_MENU_FORCE_SMALL_BAR = 5
} garnet_recover_choice_t;

typedef enum garnet_plist_patch_status {
    GARNET_PLIST_PATCH_OK = 0,
    GARNET_PLIST_PATCH_ALREADY_ZERO = 1,
    GARNET_PLIST_PATCH_INVALID_PLIST = 2,
    GARNET_PLIST_PATCH_MISSING_BOOTER = 3,
    GARNET_PLIST_PATCH_BUFFER_TOO_SMALL = 4
} garnet_plist_patch_status_t;

static inline bool garnet_recover_is_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static inline bool garnet_recover_has_prefix(const char *s, size_t len, const char *prefix, size_t prefix_len) {
    if (len < prefix_len) {
        return false;
    }
    for (size_t i = 0; i < prefix_len; ++i) {
        if (s[i] != prefix[i]) {
            return false;
        }
    }
    return true;
}

/*
 * Strip existing kill-switch targets so newly appended =0 flags are unambiguous
 * regardless of whether XNU picks the first or last occurrence.
 */
static inline bool garnet_recover_is_strip_token(const char *tok, size_t len, bool strip_safe_mode_x) {
    if (strip_safe_mode_x && len == 2u && tok[0] == '-' && tok[1] == 'x') {
        return true;
    }
    return garnet_recover_has_prefix(tok, len, "garnet=", 7u) ||
           garnet_recover_has_prefix(tok, len, "garnet-aux=", 11u);
}

static inline bool garnet_recover_append_bytes(char *out, size_t out_cap, size_t *pos, const char *src, size_t len) {
    if (*pos > out_cap || len >= out_cap - *pos) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        out[*pos + i] = src[i];
    }
    *pos += len;
    out[*pos] = '\0';
    return true;
}

static inline bool garnet_recover_build_boot_args_mode(
    const char *in,
    size_t in_len,
    bool bypass_auxkc_safe_mode,
    char *out,
    size_t out_cap,
    size_t *out_len
) {
    static const char kDisable[] = GARNET_DISABLE_BOOT_ARGS;
    static const char kSafeMode[] = GARNET_SAFE_MODE_BOOT_ARGS;
    const char *suffix = bypass_auxkc_safe_mode ? kSafeMode : kDisable;
    const size_t suffix_len = bypass_auxkc_safe_mode ? (sizeof(kSafeMode) - 1u) : (sizeof(kDisable) - 1u);

    if (out == NULL || out_cap == 0u || out_len == NULL) {
        return false;
    }
    out[0] = '\0';
    *out_len = 0u;

    const size_t effective_cap = (out_cap > GARNET_BOOT_ARGS_BUF_SIZE) ? GARNET_BOOT_ARGS_BUF_SIZE : out_cap;
    size_t pos = 0u;

    if (in != NULL && in_len > 0u) {
        size_t actual_len = 0u;
        while (actual_len < in_len && in[actual_len] != '\0') {
            actual_len++;
        }

        size_t i = 0u;
        while (i < actual_len) {
            while (i < actual_len && garnet_recover_is_space(in[i])) {
                i++;
            }
            if (i >= actual_len) {
                break;
            }
            const size_t start = i;
            while (i < actual_len && !garnet_recover_is_space(in[i])) {
                i++;
            }
            const size_t tok_len = i - start;
            if (garnet_recover_is_strip_token(in + start, tok_len, bypass_auxkc_safe_mode)) {
                continue;
            }
            if (pos > 0u) {
                if (!garnet_recover_append_bytes(out, effective_cap, &pos, " ", 1u)) {
                    out[0] = '\0';
                    return false;
                }
            }
            if (!garnet_recover_append_bytes(out, effective_cap, &pos, in + start, tok_len)) {
                out[0] = '\0';
                return false;
            }
        }
    }

    if (pos > 0u) {
        if (!garnet_recover_append_bytes(out, effective_cap, &pos, " ", 1u)) {
            out[0] = '\0';
            return false;
        }
    }
    if (!garnet_recover_append_bytes(out, effective_cap, &pos, suffix, suffix_len)) {
        out[0] = '\0';
        return false;
    }

    *out_len = pos;
    return true;
}

/*
 * Build safe boot-args from raw NVRAM bytes (may or may not be NUL-terminated).
 * Preserves unrelated tokens, strips conflicting Garnet kill-switch tokens,
 * and appends GARNET_DISABLE_BOOT_ARGS within out_cap (and GARNET_BOOT_ARGS_MAX).
 */
static inline bool garnet_recover_build_safe_boot_args(
    const char *in,
    size_t in_len,
    char *out,
    size_t out_cap,
    size_t *out_len
) {
    return garnet_recover_build_boot_args_mode(in, in_len, false, out, out_cap, out_len);
}

static inline bool garnet_recover_build_safe_mode_boot_args(
    const char *in,
    size_t in_len,
    char *out,
    size_t out_cap,
    size_t *out_len
) {
    return garnet_recover_build_boot_args_mode(in, in_len, true, out, out_cap, out_len);
}

static inline garnet_recover_choice_t garnet_recover_decode_key(uint16_t scan_code, uint16_t unicode_char) {
    if (scan_code == GARNET_EFI_SCAN_ESC || unicode_char == 0x001Bu ||
        unicode_char == (uint16_t)'q' || unicode_char == (uint16_t)'Q') {
        return GARNET_MENU_CANCEL;
    }
    if (unicode_char == (uint16_t)'1') {
        return GARNET_MENU_SAFE_BOOT_ONCE;
    }
    if (unicode_char == (uint16_t)'2') {
        return GARNET_MENU_SAFE_BOOT_UNINSTALL;
    }
    if (unicode_char == (uint16_t)'3') {
        return GARNET_MENU_SAFE_MODE_NO_AUXKC;
    }
    if (unicode_char == (uint16_t)'4') {
        return GARNET_MENU_FORCE_SMALL_BAR;
    }
    return GARNET_MENU_IGNORE;
}

static inline size_t garnet_recover_find_bytes(
    const uint8_t *buf,
    size_t len,
    const uint8_t *needle,
    size_t needle_len
) {
    if (needle_len == 0u || len < needle_len) {
        return len;
    }
    for (size_t i = 0; i <= len - needle_len; ++i) {
        size_t j = 0u;
        while (j < needle_len && buf[i + j] == needle[j]) {
            j++;
        }
        if (j == needle_len) {
            return i;
        }
    }
    return len;
}

static inline bool garnet_recover_validate_plist_bytes(const uint8_t *buf, size_t len) {
    static const uint8_t kOpen[] = { '<', 'p', 'l', 'i', 's', 't' };
    static const uint8_t kClose[] = { '<', '/', 'p', 'l', 'i', 's', 't', '>' };

    if (buf == NULL || len < GARNET_PLIST_MIN_BYTES || len > GARNET_PLIST_MAX_BYTES) {
        return false;
    }
    for (size_t i = 0u; i < len; ++i) {
        if (buf[i] == 0u) {
            return false;
        }
    }
    const size_t open = garnet_recover_find_bytes(buf, len, kOpen, sizeof(kOpen));
    if (open >= len) {
        return false;
    }
    const size_t close = garnet_recover_find_bytes(buf, len, kClose, sizeof(kClose));
    return close < len && close > open;
}

/* ---------------------------------------------------------------------------
 * Structural XML plist patcher: Booter -> Quirks -> ResizeAppleGpuBars = 0
 *
 * Freestanding, allocation-free, non-recursive (bounded container depth <= 64).
 * Ignores XML comments, strings, and other sections; fails closed on malformed
 * XML, duplicate target keys, non-integer ResizeAppleGpuBars values, or missing
 * Booter dict; preserves all surrounding bytes verbatim.
 * --------------------------------------------------------------------------- */

#define GARNET_XML_MAX_DEPTH 64u
#define GARNET_XML_MAX_INDENT 24u

enum {
    GARNET_XML_EOF = 0u,
    GARNET_XML_OPEN = 1u,
    GARNET_XML_CLOSE = 2u,
    GARNET_XML_EMPTY = 3u,
    GARNET_XML_ERROR = 4u
};

typedef struct garnet_xml_tok {
    uint8_t kind;
    size_t  start;
    size_t  end;
    size_t  name_off;
    size_t  name_len;
} garnet_xml_tok_t;

static inline bool garnet_xml_is_name_start(uint8_t c) {
    return (c >= (uint8_t)'A' && c <= (uint8_t)'Z') ||
           (c >= (uint8_t)'a' && c <= (uint8_t)'z') ||
           c == (uint8_t)'_' || c == (uint8_t)':';
}

static inline bool garnet_xml_is_name_char(uint8_t c) {
    return garnet_xml_is_name_start(c) ||
           (c >= (uint8_t)'0' && c <= (uint8_t)'9') ||
           c == (uint8_t)'-' || c == (uint8_t)'.';
}

static inline bool garnet_xml_span_eq(const uint8_t *buf, size_t off, size_t len, const char *lit) {
    size_t i = 0u;
    while (lit[i] != '\0') {
        if (i >= len || buf[off + i] != (uint8_t)lit[i]) {
            return false;
        }
        ++i;
    }
    return i == len;
}

static inline bool garnet_xml_is_scalar_tag(const uint8_t *buf, size_t off, size_t len) {
    return garnet_xml_span_eq(buf, off, len, "string") ||
           garnet_xml_span_eq(buf, off, len, "integer") ||
           garnet_xml_span_eq(buf, off, len, "real") ||
           garnet_xml_span_eq(buf, off, len, "date") ||
           garnet_xml_span_eq(buf, off, len, "data");
}

static inline bool garnet_xml_is_empty_value_tag(const uint8_t *buf, size_t off, size_t len) {
    return garnet_xml_span_eq(buf, off, len, "true") ||
           garnet_xml_span_eq(buf, off, len, "false") ||
           garnet_xml_span_eq(buf, off, len, "dict") ||
           garnet_xml_span_eq(buf, off, len, "array") ||
           garnet_xml_is_scalar_tag(buf, off, len);
}

static inline bool garnet_xml_next_tag(
    const uint8_t *buf,
    size_t len,
    size_t *pos,
    garnet_xml_tok_t *tok,
    bool require_ws_only_before
) {
    tok->kind = GARNET_XML_ERROR;
    tok->start = *pos;
    tok->end = *pos;
    tok->name_off = 0u;
    tok->name_len = 0u;

    size_t p = *pos;
    for (;;) {
        while (p < len && buf[p] != (uint8_t)'<') {
            if (require_ws_only_before && !garnet_recover_is_space((char)buf[p])) {
                return false;
            }
            ++p;
        }
        if (p >= len) {
            *pos = len;
            tok->kind = GARNET_XML_EOF;
            tok->start = len;
            tok->end = len;
            return true;
        }

        const size_t start = p;
        if (p + 1u >= len) {
            return false;
        }

        /* XML comment: <!-- ... --> */
        if (p + 3u < len && buf[p + 1u] == (uint8_t)'!' &&
            buf[p + 2u] == (uint8_t)'-' && buf[p + 3u] == (uint8_t)'-') {
            p += 4u;
            bool closed = false;
            while (p + 2u < len) {
                if (buf[p] == (uint8_t)'-' && buf[p + 1u] == (uint8_t)'-' && buf[p + 2u] == (uint8_t)'>') {
                    p += 3u;
                    closed = true;
                    break;
                }
                ++p;
            }
            if (!closed) {
                return false;
            }
            continue;
        }

        /* Processing instruction: <? ... ?> */
        if (buf[p + 1u] == (uint8_t)'?') {
            p += 2u;
            bool closed = false;
            while (p + 1u < len) {
                if (buf[p] == (uint8_t)'?' && buf[p + 1u] == (uint8_t)'>') {
                    p += 2u;
                    closed = true;
                    break;
                }
                ++p;
            }
            if (!closed) {
                return false;
            }
            continue;
        }

        /* Declaration: <!DOCTYPE ...> (reject CDATA / unterminated declarations) */
        if (buf[p + 1u] == (uint8_t)'!') {
            if (p + 2u < len && buf[p + 2u] == (uint8_t)'[') {
                return false;
            }
            p += 2u;
            uint8_t quote = 0u;
            bool closed = false;
            while (p < len) {
                const uint8_t c = buf[p++];
                if (quote != 0u) {
                    if (c == quote) {
                        quote = 0u;
                    }
                } else if (c == (uint8_t)'"' || c == (uint8_t)'\'') {
                    quote = c;
                } else if (c == (uint8_t)'<' || c == (uint8_t)'[') {
                    return false;
                } else if (c == (uint8_t)'>') {
                    closed = true;
                    break;
                }
            }
            if (!closed || quote != 0u) {
                return false;
            }
            continue;
        }

        /* Close tag: </name> */
        if (buf[p + 1u] == (uint8_t)'/') {
            p += 2u;
            if (p >= len || !garnet_xml_is_name_start(buf[p])) {
                return false;
            }
            const size_t name_off = p;
            while (p < len && garnet_xml_is_name_char(buf[p])) {
                ++p;
            }
            const size_t name_len = p - name_off;
            while (p < len && garnet_recover_is_space((char)buf[p])) {
                ++p;
            }
            if (p >= len || buf[p] != (uint8_t)'>') {
                return false;
            }
            ++p;
            *pos = p;
            tok->kind = GARNET_XML_CLOSE;
            tok->start = start;
            tok->end = p;
            tok->name_off = name_off;
            tok->name_len = name_len;
            return true;
        }

        /* Open or empty tag: <name ...> or <name .../> */
        ++p;
        if (p >= len || !garnet_xml_is_name_start(buf[p])) {
            return false;
        }
        const size_t name_off = p;
        while (p < len && garnet_xml_is_name_char(buf[p])) {
            ++p;
        }
        const size_t name_len = p - name_off;

        uint8_t quote = 0u;
        bool closed = false;
        bool is_empty = false;
        while (p < len) {
            const uint8_t c = buf[p];
            if (quote != 0u) {
                if (c == quote) {
                    quote = 0u;
                }
                ++p;
            } else if (c == (uint8_t)'"' || c == (uint8_t)'\'') {
                quote = c;
                ++p;
            } else if (c == (uint8_t)'<') {
                return false;
            } else if (c == (uint8_t)'>') {
                is_empty = (p > name_off + name_len && buf[p - 1u] == (uint8_t)'/');
                ++p;
                closed = true;
                break;
            } else {
                ++p;
            }
        }
        if (!closed || quote != 0u) {
            return false;
        }
        *pos = p;
        tok->kind = is_empty ? GARNET_XML_EMPTY : GARNET_XML_OPEN;
        tok->start = start;
        tok->end = p;
        tok->name_off = name_off;
        tok->name_len = name_len;
        return true;
    }
}

static inline bool garnet_xml_consume_close(
    const uint8_t *buf,
    size_t len,
    size_t *pos,
    const uint8_t *want_name,
    size_t want_len,
    size_t *close_start_out
) {
    garnet_xml_tok_t close_tok;
    if (!garnet_xml_next_tag(buf, len, pos, &close_tok, false)) {
        return false;
    }
    if (close_tok.kind != GARNET_XML_CLOSE || close_tok.name_len != want_len) {
        return false;
    }
    for (size_t i = 0u; i < want_len; ++i) {
        if (buf[close_tok.name_off + i] != want_name[i]) {
            return false;
        }
    }
    if (close_start_out != NULL) {
        *close_start_out = close_tok.start;
    }
    return true;
}

static inline bool garnet_xml_read_key_span(
    const uint8_t *buf,
    size_t len,
    size_t *pos,
    const garnet_xml_tok_t *open_tok,
    size_t *text_off_out,
    size_t *text_len_out
) {
    if (!garnet_xml_span_eq(buf, open_tok->name_off, open_tok->name_len, "key")) {
        return false;
    }
    if (open_tok->kind == GARNET_XML_EMPTY) {
        *text_off_out = open_tok->end;
        *text_len_out = 0u;
        return true;
    }
    if (open_tok->kind != GARNET_XML_OPEN) {
        return false;
    }
    size_t close_start = 0u;
    if (!garnet_xml_consume_close(buf, len, pos, (const uint8_t *)"key", 3u, &close_start)) {
        return false;
    }
    if (close_start < open_tok->end) {
        return false;
    }
    *text_off_out = open_tok->end;
    *text_len_out = close_start - open_tok->end;
    return true;
}

static inline bool garnet_xml_skip_value(
    const uint8_t *buf,
    size_t len,
    size_t *pos,
    const garnet_xml_tok_t *first_tok
) {
    uint8_t stack_kind[GARNET_XML_MAX_DEPTH]; /* 0 = dict, 1 = array */
    uint8_t expect_val[GARNET_XML_MAX_DEPTH]; /* for dict: 0 = expect key or </dict>, 1 = expect value */
    size_t depth = 0u;

    garnet_xml_tok_t tok = *first_tok;
    for (;;) {
        if (tok.kind == GARNET_XML_EMPTY) {
            if (!garnet_xml_is_empty_value_tag(buf, tok.name_off, tok.name_len)) {
                return false;
            }
        } else if (tok.kind == GARNET_XML_OPEN) {
            if (garnet_xml_span_eq(buf, tok.name_off, tok.name_len, "dict")) {
                if (depth >= GARNET_XML_MAX_DEPTH) {
                    return false;
                }
                stack_kind[depth] = 0u;
                expect_val[depth] = 0u;
                ++depth;
            } else if (garnet_xml_span_eq(buf, tok.name_off, tok.name_len, "array")) {
                if (depth >= GARNET_XML_MAX_DEPTH) {
                    return false;
                }
                stack_kind[depth] = 1u;
                expect_val[depth] = 0u;
                ++depth;
            } else if (garnet_xml_is_scalar_tag(buf, tok.name_off, tok.name_len)) {
                if (!garnet_xml_consume_close(buf, len, pos, buf + tok.name_off, tok.name_len, NULL)) {
                    return false;
                }
            } else {
                return false;
            }
        } else {
            return false;
        }

        while (depth > 0u) {
            if (!garnet_xml_next_tag(buf, len, pos, &tok, true) || tok.kind == GARNET_XML_EOF) {
                return false;
            }
            if (stack_kind[depth - 1u] == 0u) {
                if (expect_val[depth - 1u] == 0u) {
                    if (tok.kind == GARNET_XML_CLOSE &&
                        garnet_xml_span_eq(buf, tok.name_off, tok.name_len, "dict")) {
                        --depth;
                        continue;
                    }
                    size_t k_off = 0u;
                    size_t k_len = 0u;
                    if (!garnet_xml_read_key_span(buf, len, pos, &tok, &k_off, &k_len)) {
                        return false;
                    }
                    expect_val[depth - 1u] = 1u;
                    continue;
                }
                expect_val[depth - 1u] = 0u;
                break; /* process tok as the dict value */
            } else {
                if (tok.kind == GARNET_XML_CLOSE &&
                    garnet_xml_span_eq(buf, tok.name_off, tok.name_len, "array")) {
                    --depth;
                    continue;
                }
                break; /* process tok as the array element */
            }
        }

        if (depth == 0u) {
            return true;
        }
    }
}

static inline bool garnet_xml_parse_signed_int_text(
    const uint8_t *buf,
    size_t start,
    size_t end,
    bool *is_zero_out
) {
    *is_zero_out = false;
    while (start < end && garnet_recover_is_space((char)buf[start])) {
        ++start;
    }
    while (end > start && garnet_recover_is_space((char)buf[end - 1u])) {
        --end;
    }
    if (start >= end || end - start > 20u) {
        return false;
    }
    bool has_sign = false;
    if (buf[start] == (uint8_t)'-' || buf[start] == (uint8_t)'+') {
        has_sign = true;
        ++start;
    }
    if (start >= end) {
        return false;
    }
    bool all_zero = true;
    for (size_t i = start; i < end; ++i) {
        if (buf[i] < (uint8_t)'0' || buf[i] > (uint8_t)'9') {
            return false;
        }
        if (buf[i] != (uint8_t)'0') {
            all_zero = false;
        }
    }
    *is_zero_out = all_zero && !has_sign;
    return true;
}

static inline bool garnet_xml_copy_bytes(
    uint8_t *dst,
    size_t dst_cap,
    size_t *dst_pos,
    const uint8_t *src,
    size_t len
) {
    if (*dst_pos > dst_cap || len > dst_cap - *dst_pos) {
        return false;
    }
    for (size_t i = 0u; i < len; ++i) {
        dst[*dst_pos + i] = src[i];
    }
    *dst_pos += len;
    return true;
}

static inline bool garnet_xml_copy_cstr(
    uint8_t *dst,
    size_t dst_cap,
    size_t *dst_pos,
    const char *s
) {
    size_t n = 0u;
    while (s[n] != '\0') {
        ++n;
    }
    return garnet_xml_copy_bytes(dst, dst_cap, dst_pos, (const uint8_t *)s, n);
}

static inline bool garnet_xml_line_indent_before(
    const uint8_t *buf,
    size_t offset,
    size_t *line_start_out,
    size_t *indent_len_out
) {
    size_t p = offset;
    while (p > 0u && (buf[p - 1u] == (uint8_t)' ' || buf[p - 1u] == (uint8_t)'\t')) {
        --p;
    }
    if (p > 0u && buf[p - 1u] == (uint8_t)'\n') {
        *line_start_out = p;
        size_t ind = offset - p;
        if (ind > GARNET_XML_MAX_INDENT) {
            ind = GARNET_XML_MAX_INDENT;
        }
        *indent_len_out = ind;
        return true;
    }
    *line_start_out = offset;
    *indent_len_out = 0u;
    return false;
}

static inline void garnet_xml_detect_newline(
    const uint8_t *buf,
    size_t len,
    const char **nl_out,
    bool *has_newlines_out
) {
    *nl_out = "\n";
    *has_newlines_out = false;
    for (size_t i = 0u; i < len; ++i) {
        if (buf[i] == (uint8_t)'\n') {
            *has_newlines_out = true;
            if (i > 0u && buf[i - 1u] == (uint8_t)'\r') {
                *nl_out = "\r\n";
            }
            return;
        }
    }
}

/*
 * Patch Booter -> Quirks -> ResizeAppleGpuBars to 0 (256 MiB Small-BAR) in an
 * OpenCore XML config.plist while preserving all surrounding XML byte-for-byte.
 *
 * Returns:
 *   GARNET_PLIST_PATCH_OK              - patched plist written to out[0..*out_len)
 *   GARNET_PLIST_PATCH_ALREADY_ZERO    - already 0; original bytes copied to out[0..*out_len)
 *   GARNET_PLIST_PATCH_MISSING_BOOTER  - valid plist envelope but no Booter dict
 *   GARNET_PLIST_PATCH_INVALID_PLIST   - malformed XML, duplicate keys, or bad value type
 *   GARNET_PLIST_PATCH_BUFFER_TOO_SMALL - output would exceed out_cap or 4 MiB limit
 */
static inline garnet_plist_patch_status_t garnet_recover_patch_small_bar_plist(
    const uint8_t *in,
    size_t in_len,
    uint8_t *out,
    size_t out_cap,
    size_t *out_len
) {
    enum {
        EDIT_NONE = 0u,
        EDIT_REPLACE_INT = 1u,
        EDIT_INSERT_KEY_IN_QUIRKS = 2u,
        EDIT_EXPAND_EMPTY_QUIRKS = 3u,
        EDIT_INSERT_QUIRKS_IN_BOOTER = 4u,
        EDIT_EXPAND_EMPTY_BOOTER = 5u
    };

    if (out_len != NULL) {
        *out_len = 0u;
    }
    if (in == NULL || out == NULL || out_len == NULL || in == out) {
        return GARNET_PLIST_PATCH_INVALID_PLIST;
    }
    if (!garnet_recover_validate_plist_bytes(in, in_len)) {
        return GARNET_PLIST_PATCH_INVALID_PLIST;
    }

    size_t pos = 0u;
    if (in_len >= 3u && in[0] == 0xEFu && in[1] == 0xBBu && in[2] == 0xBFu) {
        pos = 3u; /* preserve optional UTF-8 BOM verbatim */
    }
    garnet_xml_tok_t tok;
    if (!garnet_xml_next_tag(in, in_len, &pos, &tok, true) ||
        tok.kind != GARNET_XML_OPEN ||
        !garnet_xml_span_eq(in, tok.name_off, tok.name_len, "plist")) {
        return GARNET_PLIST_PATCH_INVALID_PLIST;
    }

    if (!garnet_xml_next_tag(in, in_len, &pos, &tok, true)) {
        return GARNET_PLIST_PATCH_INVALID_PLIST;
    }
    if (tok.kind == GARNET_XML_EMPTY && garnet_xml_span_eq(in, tok.name_off, tok.name_len, "dict")) {
        if (!garnet_xml_next_tag(in, in_len, &pos, &tok, true) ||
            tok.kind != GARNET_XML_CLOSE ||
            !garnet_xml_span_eq(in, tok.name_off, tok.name_len, "plist")) {
            return GARNET_PLIST_PATCH_INVALID_PLIST;
        }
        if (!garnet_xml_next_tag(in, in_len, &pos, &tok, true) || tok.kind != GARNET_XML_EOF) {
            return GARNET_PLIST_PATCH_INVALID_PLIST;
        }
        return GARNET_PLIST_PATCH_MISSING_BOOTER;
    }
    if (tok.kind != GARNET_XML_OPEN || !garnet_xml_span_eq(in, tok.name_off, tok.name_len, "dict")) {
        return GARNET_PLIST_PATCH_INVALID_PLIST;
    }

    bool found_booter = false;
    bool already_zero = false;
    uint32_t edit_mode = EDIT_NONE;
    size_t edit_start = 0u;
    size_t edit_end = 0u;
    size_t sample_key_off = 0u;
    bool have_sample_key = false;

    /* Walk top-level root <dict> completely so trailing corruption fails closed. */
    for (;;) {
        if (!garnet_xml_next_tag(in, in_len, &pos, &tok, true) || tok.kind == GARNET_XML_EOF) {
            return GARNET_PLIST_PATCH_INVALID_PLIST;
        }
        if (tok.kind == GARNET_XML_CLOSE && garnet_xml_span_eq(in, tok.name_off, tok.name_len, "dict")) {
            break;
        }
        size_t root_key_off = 0u;
        size_t root_key_len = 0u;
        if (!garnet_xml_read_key_span(in, in_len, &pos, &tok, &root_key_off, &root_key_len)) {
            return GARNET_PLIST_PATCH_INVALID_PLIST;
        }
        garnet_xml_tok_t val_tok;
        if (!garnet_xml_next_tag(in, in_len, &pos, &val_tok, true) || val_tok.kind == GARNET_XML_EOF) {
            return GARNET_PLIST_PATCH_INVALID_PLIST;
        }

        if (!garnet_xml_span_eq(in, root_key_off, root_key_len, "Booter")) {
            if (!garnet_xml_skip_value(in, in_len, &pos, &val_tok)) {
                return GARNET_PLIST_PATCH_INVALID_PLIST;
            }
            continue;
        }

        if (found_booter) {
            return GARNET_PLIST_PATCH_INVALID_PLIST; /* duplicate Booter key */
        }
        found_booter = true;

        if (val_tok.kind == GARNET_XML_EMPTY &&
            garnet_xml_span_eq(in, val_tok.name_off, val_tok.name_len, "dict")) {
            edit_mode = EDIT_EXPAND_EMPTY_BOOTER;
            edit_start = val_tok.start;
            edit_end = val_tok.end;
            continue;
        }
        if (val_tok.kind != GARNET_XML_OPEN ||
            !garnet_xml_span_eq(in, val_tok.name_off, val_tok.name_len, "dict")) {
            return GARNET_PLIST_PATCH_INVALID_PLIST;
        }

        /* Walk Booter <dict>. */
        bool found_quirks = false;
        size_t booter_sample_key_off = 0u;
        bool have_booter_sample = false;
        for (;;) {
            if (!garnet_xml_next_tag(in, in_len, &pos, &tok, true) || tok.kind == GARNET_XML_EOF) {
                return GARNET_PLIST_PATCH_INVALID_PLIST;
            }
            if (tok.kind == GARNET_XML_CLOSE &&
                garnet_xml_span_eq(in, tok.name_off, tok.name_len, "dict")) {
                if (!found_quirks) {
                    edit_mode = EDIT_INSERT_QUIRKS_IN_BOOTER;
                    edit_start = tok.start;
                    edit_end = tok.start;
                    sample_key_off = booter_sample_key_off;
                    have_sample_key = have_booter_sample;
                }
                break;
            }
            const size_t bkey_tag_start = tok.start;
            size_t bkey_off = 0u;
            size_t bkey_len = 0u;
            if (!garnet_xml_read_key_span(in, in_len, &pos, &tok, &bkey_off, &bkey_len)) {
                return GARNET_PLIST_PATCH_INVALID_PLIST;
            }
            if (!have_booter_sample) {
                booter_sample_key_off = bkey_tag_start;
                have_booter_sample = true;
            }

            garnet_xml_tok_t bval_tok;
            if (!garnet_xml_next_tag(in, in_len, &pos, &bval_tok, true) || bval_tok.kind == GARNET_XML_EOF) {
                return GARNET_PLIST_PATCH_INVALID_PLIST;
            }

            if (!garnet_xml_span_eq(in, bkey_off, bkey_len, "Quirks")) {
                if (!garnet_xml_skip_value(in, in_len, &pos, &bval_tok)) {
                    return GARNET_PLIST_PATCH_INVALID_PLIST;
                }
                continue;
            }

            if (found_quirks) {
                return GARNET_PLIST_PATCH_INVALID_PLIST; /* duplicate Quirks key */
            }
            found_quirks = true;

            if (bval_tok.kind == GARNET_XML_EMPTY &&
                garnet_xml_span_eq(in, bval_tok.name_off, bval_tok.name_len, "dict")) {
                edit_mode = EDIT_EXPAND_EMPTY_QUIRKS;
                edit_start = bval_tok.start;
                edit_end = bval_tok.end;
                continue;
            }
            if (bval_tok.kind != GARNET_XML_OPEN ||
                !garnet_xml_span_eq(in, bval_tok.name_off, bval_tok.name_len, "dict")) {
                return GARNET_PLIST_PATCH_INVALID_PLIST;
            }

            /* Walk Booter -> Quirks <dict>. */
            bool found_resize = false;
            size_t quirks_sample_key_off = 0u;
            bool have_quirks_sample = false;
            for (;;) {
                if (!garnet_xml_next_tag(in, in_len, &pos, &tok, true) || tok.kind == GARNET_XML_EOF) {
                    return GARNET_PLIST_PATCH_INVALID_PLIST;
                }
                if (tok.kind == GARNET_XML_CLOSE &&
                    garnet_xml_span_eq(in, tok.name_off, tok.name_len, "dict")) {
                    if (!found_resize) {
                        edit_mode = EDIT_INSERT_KEY_IN_QUIRKS;
                        edit_start = tok.start;
                        edit_end = tok.start;
                        sample_key_off = quirks_sample_key_off;
                        have_sample_key = have_quirks_sample;
                    }
                    break;
                }
                const size_t qkey_tag_start = tok.start;
                size_t qkey_off = 0u;
                size_t qkey_len = 0u;
                if (!garnet_xml_read_key_span(in, in_len, &pos, &tok, &qkey_off, &qkey_len)) {
                    return GARNET_PLIST_PATCH_INVALID_PLIST;
                }
                if (!have_quirks_sample) {
                    quirks_sample_key_off = qkey_tag_start;
                    have_quirks_sample = true;
                }

                garnet_xml_tok_t qval_tok;
                if (!garnet_xml_next_tag(in, in_len, &pos, &qval_tok, true) || qval_tok.kind == GARNET_XML_EOF) {
                    return GARNET_PLIST_PATCH_INVALID_PLIST;
                }

                if (!garnet_xml_span_eq(in, qkey_off, qkey_len, "ResizeAppleGpuBars")) {
                    if (!garnet_xml_skip_value(in, in_len, &pos, &qval_tok)) {
                        return GARNET_PLIST_PATCH_INVALID_PLIST;
                    }
                    continue;
                }

                if (found_resize) {
                    return GARNET_PLIST_PATCH_INVALID_PLIST; /* duplicate ResizeAppleGpuBars key */
                }
                found_resize = true;

                if (qval_tok.kind != GARNET_XML_OPEN ||
                    !garnet_xml_span_eq(in, qval_tok.name_off, qval_tok.name_len, "integer")) {
                    return GARNET_PLIST_PATCH_INVALID_PLIST;
                }
                size_t int_close_start = 0u;
                if (!garnet_xml_consume_close(in, in_len, &pos, (const uint8_t *)"integer", 7u, &int_close_start)) {
                    return GARNET_PLIST_PATCH_INVALID_PLIST;
                }
                if (int_close_start < qval_tok.end) {
                    return GARNET_PLIST_PATCH_INVALID_PLIST;
                }
                bool is_zero = false;
                if (!garnet_xml_parse_signed_int_text(in, qval_tok.end, int_close_start, &is_zero)) {
                    return GARNET_PLIST_PATCH_INVALID_PLIST;
                }
                if (is_zero) {
                    already_zero = true;
                    edit_mode = EDIT_NONE;
                } else {
                    edit_mode = EDIT_REPLACE_INT;
                    edit_start = qval_tok.end;
                    edit_end = int_close_start;
                }
            }
        }
    }

    /* Require exact closing </plist> and whitespace-only EOF tail. */
    if (!garnet_xml_next_tag(in, in_len, &pos, &tok, true) ||
        tok.kind != GARNET_XML_CLOSE ||
        !garnet_xml_span_eq(in, tok.name_off, tok.name_len, "plist")) {
        return GARNET_PLIST_PATCH_INVALID_PLIST;
    }
    if (!garnet_xml_next_tag(in, in_len, &pos, &tok, true) || tok.kind != GARNET_XML_EOF) {
        return GARNET_PLIST_PATCH_INVALID_PLIST;
    }

    if (!found_booter) {
        return GARNET_PLIST_PATCH_MISSING_BOOTER;
    }

    if (already_zero || edit_mode == EDIT_NONE) {
        if (in_len > out_cap || in_len > GARNET_PLIST_MAX_BYTES) {
            return GARNET_PLIST_PATCH_BUFFER_TOO_SMALL;
        }
        size_t dst_pos = 0u;
        if (!garnet_xml_copy_bytes(out, out_cap, &dst_pos, in, in_len)) {
            return GARNET_PLIST_PATCH_BUFFER_TOO_SMALL;
        }
        *out_len = dst_pos;
        return GARNET_PLIST_PATCH_ALREADY_ZERO;
    }

    const char *nl = "\n";
    bool has_nl = false;
    garnet_xml_detect_newline(in, in_len, &nl, &has_nl);

    /* Build replacement snippet in bounded stack buffer. */
    uint8_t snippet[GARNET_SMALL_BAR_PATCH_SLACK_BYTES];
    size_t snip_len = 0u;
    size_t replace_from = edit_start;
    size_t replace_to = edit_end;

    if (edit_mode == EDIT_REPLACE_INT) {
        if (!garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, "0")) {
            return GARNET_PLIST_PATCH_BUFFER_TOO_SMALL;
        }
    } else if (edit_mode == EDIT_INSERT_KEY_IN_QUIRKS) {
        size_t close_line = 0u;
        size_t close_ind_len = 0u;
        const bool close_on_nl = garnet_xml_line_indent_before(in, edit_start, &close_line, &close_ind_len);

        if (close_on_nl) {
            replace_from = close_line;
            replace_to = close_line;
            size_t child_line = 0u;
            size_t child_ind_len = 0u;
            const bool have_child_ind =
                have_sample_key && garnet_xml_line_indent_before(in, sample_key_off, &child_line, &child_ind_len);

            const uint8_t *ind_ptr = have_child_ind ? (in + child_line) : (in + close_line);
            const size_t ind_base = have_child_ind ? child_ind_len : close_ind_len;
            const bool add_tab = !have_child_ind;

            bool ok = true;
            ok = ok && garnet_xml_copy_bytes(snippet, sizeof(snippet), &snip_len, ind_ptr, ind_base);
            if (add_tab) ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, "\t");
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, "<key>ResizeAppleGpuBars</key>");
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, nl);
            ok = ok && garnet_xml_copy_bytes(snippet, sizeof(snippet), &snip_len, ind_ptr, ind_base);
            if (add_tab) ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, "\t");
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, "<integer>0</integer>");
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, nl);
            if (!ok) {
                return GARNET_PLIST_PATCH_BUFFER_TOO_SMALL;
            }
        } else {
            if (!garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len,
                                      "<key>ResizeAppleGpuBars</key><integer>0</integer>")) {
                return GARNET_PLIST_PATCH_BUFFER_TOO_SMALL;
            }
        }
    } else if (edit_mode == EDIT_EXPAND_EMPTY_QUIRKS) {
        size_t tag_line = 0u;
        size_t tag_ind_len = 0u;
        const bool on_nl = has_nl && garnet_xml_line_indent_before(in, edit_start, &tag_line, &tag_ind_len);
        bool ok = true;
        if (on_nl) {
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, "<dict>");
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, nl);
            ok = ok && garnet_xml_copy_bytes(snippet, sizeof(snippet), &snip_len, in + tag_line, tag_ind_len);
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, "\t<key>ResizeAppleGpuBars</key>");
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, nl);
            ok = ok && garnet_xml_copy_bytes(snippet, sizeof(snippet), &snip_len, in + tag_line, tag_ind_len);
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, "\t<integer>0</integer>");
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, nl);
            ok = ok && garnet_xml_copy_bytes(snippet, sizeof(snippet), &snip_len, in + tag_line, tag_ind_len);
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, "</dict>");
        } else {
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len,
                                            "<dict><key>ResizeAppleGpuBars</key><integer>0</integer></dict>");
        }
        if (!ok) {
            return GARNET_PLIST_PATCH_BUFFER_TOO_SMALL;
        }
    } else if (edit_mode == EDIT_INSERT_QUIRKS_IN_BOOTER) {
        size_t close_line = 0u;
        size_t close_ind_len = 0u;
        const bool close_on_nl = garnet_xml_line_indent_before(in, edit_start, &close_line, &close_ind_len);

        if (close_on_nl) {
            replace_from = close_line;
            replace_to = close_line;
            size_t child_line = 0u;
            size_t child_ind_len = 0u;
            const bool have_child_ind =
                have_sample_key && garnet_xml_line_indent_before(in, sample_key_off, &child_line, &child_ind_len);

            const uint8_t *ind_ptr = have_child_ind ? (in + child_line) : (in + close_line);
            const size_t ind_base = have_child_ind ? child_ind_len : close_ind_len;
            const bool add_tab = !have_child_ind;

            bool ok = true;
            ok = ok && garnet_xml_copy_bytes(snippet, sizeof(snippet), &snip_len, ind_ptr, ind_base);
            if (add_tab) ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, "\t");
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, "<key>Quirks</key>");
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, nl);
            ok = ok && garnet_xml_copy_bytes(snippet, sizeof(snippet), &snip_len, ind_ptr, ind_base);
            if (add_tab) ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, "\t");
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, "<dict>");
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, nl);
            ok = ok && garnet_xml_copy_bytes(snippet, sizeof(snippet), &snip_len, ind_ptr, ind_base);
            if (add_tab) ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, "\t");
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, "\t<key>ResizeAppleGpuBars</key>");
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, nl);
            ok = ok && garnet_xml_copy_bytes(snippet, sizeof(snippet), &snip_len, ind_ptr, ind_base);
            if (add_tab) ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, "\t");
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, "\t<integer>0</integer>");
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, nl);
            ok = ok && garnet_xml_copy_bytes(snippet, sizeof(snippet), &snip_len, ind_ptr, ind_base);
            if (add_tab) ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, "\t");
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, "</dict>");
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, nl);
            if (!ok) {
                return GARNET_PLIST_PATCH_BUFFER_TOO_SMALL;
            }
        } else {
            if (!garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len,
                                      "<key>Quirks</key><dict><key>ResizeAppleGpuBars</key><integer>0</integer></dict>")) {
                return GARNET_PLIST_PATCH_BUFFER_TOO_SMALL;
            }
        }
    } else if (edit_mode == EDIT_EXPAND_EMPTY_BOOTER) {
        size_t tag_line = 0u;
        size_t tag_ind_len = 0u;
        const bool on_nl = has_nl && garnet_xml_line_indent_before(in, edit_start, &tag_line, &tag_ind_len);
        bool ok = true;
        if (on_nl) {
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, "<dict>");
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, nl);
            ok = ok && garnet_xml_copy_bytes(snippet, sizeof(snippet), &snip_len, in + tag_line, tag_ind_len);
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, "\t<key>Quirks</key>");
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, nl);
            ok = ok && garnet_xml_copy_bytes(snippet, sizeof(snippet), &snip_len, in + tag_line, tag_ind_len);
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, "\t<dict>");
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, nl);
            ok = ok && garnet_xml_copy_bytes(snippet, sizeof(snippet), &snip_len, in + tag_line, tag_ind_len);
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, "\t\t<key>ResizeAppleGpuBars</key>");
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, nl);
            ok = ok && garnet_xml_copy_bytes(snippet, sizeof(snippet), &snip_len, in + tag_line, tag_ind_len);
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, "\t\t<integer>0</integer>");
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, nl);
            ok = ok && garnet_xml_copy_bytes(snippet, sizeof(snippet), &snip_len, in + tag_line, tag_ind_len);
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, "\t</dict>");
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, nl);
            ok = ok && garnet_xml_copy_bytes(snippet, sizeof(snippet), &snip_len, in + tag_line, tag_ind_len);
            ok = ok && garnet_xml_copy_cstr(snippet, sizeof(snippet), &snip_len, "</dict>");
        } else {
            ok = ok && garnet_xml_copy_cstr(
                snippet, sizeof(snippet), &snip_len,
                "<dict><key>Quirks</key><dict><key>ResizeAppleGpuBars</key><integer>0</integer></dict></dict>"
            );
        }
        if (!ok) {
            return GARNET_PLIST_PATCH_BUFFER_TOO_SMALL;
        }
    } else {
        return GARNET_PLIST_PATCH_INVALID_PLIST;
    }

    if (replace_from > replace_to || replace_to > in_len) {
        return GARNET_PLIST_PATCH_INVALID_PLIST;
    }
    const size_t tail_len = in_len - replace_to;
    if (snip_len > GARNET_PLIST_MAX_BYTES ||
        replace_from > GARNET_PLIST_MAX_BYTES - snip_len ||
        tail_len > GARNET_PLIST_MAX_BYTES - snip_len - replace_from) {
        return GARNET_PLIST_PATCH_BUFFER_TOO_SMALL;
    }
    const size_t new_len = replace_from + snip_len + tail_len;
    if (new_len > out_cap) {
        return GARNET_PLIST_PATCH_BUFFER_TOO_SMALL;
    }

    size_t dst_pos = 0u;
    if (!garnet_xml_copy_bytes(out, out_cap, &dst_pos, in, replace_from) ||
        !garnet_xml_copy_bytes(out, out_cap, &dst_pos, snippet, snip_len) ||
        !garnet_xml_copy_bytes(out, out_cap, &dst_pos, in + replace_to, tail_len)) {
        return GARNET_PLIST_PATCH_BUFFER_TOO_SMALL;
    }
    if (!garnet_recover_validate_plist_bytes(out, dst_pos)) {
        return GARNET_PLIST_PATCH_INVALID_PLIST;
    }

    *out_len = dst_pos;
    return GARNET_PLIST_PATCH_OK;
}

typedef bool (*garnet_recover_kext_exists_fn)(
    void *ctx,
    const uint8_t *bundle_path,
    size_t bundle_path_len,
    const uint8_t *plist_path,
    size_t plist_path_len
);

/* Walks Kernel -> Add in an XML OpenCore plist and disables (<true/> -> <false/>)
 * any enabled entry whose bundle/plist is reported missing by `exists_fn`.
 * Streams edits in a single O(N) pass with zero heap allocation and preserves all
 * other bytes verbatim. Returns GARNET_PLIST_PATCH_OK on success (including when
 * `out_disabled_count == 0`, in which case `out` equals `in` byte-for-byte). */
static inline garnet_plist_patch_status_t garnet_recover_sanitize_missing_kexts(
    const uint8_t *in,
    size_t in_len,
    garnet_recover_kext_exists_fn exists_fn,
    void *ctx,
    uint8_t *out,
    size_t out_cap,
    size_t *out_len,
    size_t *out_disabled_count
) {
    if (out_len != NULL) {
        *out_len = 0u;
    }
    if (out_disabled_count != NULL) {
        *out_disabled_count = 0u;
    }
    if (in == NULL || out == NULL || out_len == NULL || exists_fn == NULL || in == out) {
        return GARNET_PLIST_PATCH_INVALID_PLIST;
    }
    if (!garnet_recover_validate_plist_bytes(in, in_len)) {
        return GARNET_PLIST_PATCH_INVALID_PLIST;
    }

    size_t pos = 0u;
    if (in_len >= 3u && in[0] == 0xEFu && in[1] == 0xBBu && in[2] == 0xBFu) {
        pos = 3u;
    }
    garnet_xml_tok_t tok;
    if (!garnet_xml_next_tag(in, in_len, &pos, &tok, true) ||
        tok.kind != GARNET_XML_OPEN ||
        !garnet_xml_span_eq(in, tok.name_off, tok.name_len, "plist")) {
        return GARNET_PLIST_PATCH_INVALID_PLIST;
    }
    if (!garnet_xml_next_tag(in, in_len, &pos, &tok, true)) {
        return GARNET_PLIST_PATCH_INVALID_PLIST;
    }

    size_t cursor = 0u;
    size_t dst_pos = 0u;
    size_t disabled_count = 0u;

    if (tok.kind == GARNET_XML_EMPTY && garnet_xml_span_eq(in, tok.name_off, tok.name_len, "dict")) {
        /* Empty root dict: nothing to disable. */
    } else if (tok.kind == GARNET_XML_OPEN && garnet_xml_span_eq(in, tok.name_off, tok.name_len, "dict")) {
        for (;;) {
            if (!garnet_xml_next_tag(in, in_len, &pos, &tok, true) || tok.kind == GARNET_XML_EOF) {
                return GARNET_PLIST_PATCH_INVALID_PLIST;
            }
            if (tok.kind == GARNET_XML_CLOSE && garnet_xml_span_eq(in, tok.name_off, tok.name_len, "dict")) {
                break;
            }
            size_t rkey_off = 0u, rkey_len = 0u;
            if (!garnet_xml_read_key_span(in, in_len, &pos, &tok, &rkey_off, &rkey_len)) {
                return GARNET_PLIST_PATCH_INVALID_PLIST;
            }
            garnet_xml_tok_t rval;
            if (!garnet_xml_next_tag(in, in_len, &pos, &rval, true) || rval.kind == GARNET_XML_EOF) {
                return GARNET_PLIST_PATCH_INVALID_PLIST;
            }
            if (!garnet_xml_span_eq(in, rkey_off, rkey_len, "Kernel")) {
                if (!garnet_xml_skip_value(in, in_len, &pos, &rval)) {
                    return GARNET_PLIST_PATCH_INVALID_PLIST;
                }
                continue;
            }
            if (rval.kind == GARNET_XML_EMPTY && garnet_xml_span_eq(in, rval.name_off, rval.name_len, "dict")) {
                continue;
            }
            if (rval.kind != GARNET_XML_OPEN || !garnet_xml_span_eq(in, rval.name_off, rval.name_len, "dict")) {
                return GARNET_PLIST_PATCH_INVALID_PLIST;
            }

            /* Walk Kernel <dict>. */
            for (;;) {
                if (!garnet_xml_next_tag(in, in_len, &pos, &tok, true) || tok.kind == GARNET_XML_EOF) {
                    return GARNET_PLIST_PATCH_INVALID_PLIST;
                }
                if (tok.kind == GARNET_XML_CLOSE && garnet_xml_span_eq(in, tok.name_off, tok.name_len, "dict")) {
                    break;
                }
                size_t kkey_off = 0u, kkey_len = 0u;
                if (!garnet_xml_read_key_span(in, in_len, &pos, &tok, &kkey_off, &kkey_len)) {
                    return GARNET_PLIST_PATCH_INVALID_PLIST;
                }
                garnet_xml_tok_t kval;
                if (!garnet_xml_next_tag(in, in_len, &pos, &kval, true) || kval.kind == GARNET_XML_EOF) {
                    return GARNET_PLIST_PATCH_INVALID_PLIST;
                }
                if (!garnet_xml_span_eq(in, kkey_off, kkey_len, "Add")) {
                    if (!garnet_xml_skip_value(in, in_len, &pos, &kval)) {
                        return GARNET_PLIST_PATCH_INVALID_PLIST;
                    }
                    continue;
                }
                if (kval.kind == GARNET_XML_EMPTY && garnet_xml_span_eq(in, kval.name_off, kval.name_len, "array")) {
                    continue;
                }
                if (kval.kind != GARNET_XML_OPEN || !garnet_xml_span_eq(in, kval.name_off, kval.name_len, "array")) {
                    return GARNET_PLIST_PATCH_INVALID_PLIST;
                }

                /* Walk Kernel -> Add <array>. */
                for (;;) {
                    if (!garnet_xml_next_tag(in, in_len, &pos, &tok, true) || tok.kind == GARNET_XML_EOF) {
                        return GARNET_PLIST_PATCH_INVALID_PLIST;
                    }
                    if (tok.kind == GARNET_XML_CLOSE && garnet_xml_span_eq(in, tok.name_off, tok.name_len, "array")) {
                        break;
                    }
                    if (tok.kind == GARNET_XML_EMPTY && garnet_xml_span_eq(in, tok.name_off, tok.name_len, "dict")) {
                        continue;
                    }
                    if (tok.kind != GARNET_XML_OPEN || !garnet_xml_span_eq(in, tok.name_off, tok.name_len, "dict")) {
                        if (!garnet_xml_skip_value(in, in_len, &pos, &tok)) {
                            return GARNET_PLIST_PATCH_INVALID_PLIST;
                        }
                        continue;
                    }

                    size_t bundle_off = 0u, bundle_len = 0u;
                    size_t plist_off = 0u, plist_len = 0u;
                    bool has_enabled_true = false;
                    size_t enabled_start = 0u, enabled_end = 0u;

                    /* Walk one kext <dict>. */
                    for (;;) {
                        if (!garnet_xml_next_tag(in, in_len, &pos, &tok, true) || tok.kind == GARNET_XML_EOF) {
                            return GARNET_PLIST_PATCH_INVALID_PLIST;
                        }
                        if (tok.kind == GARNET_XML_CLOSE && garnet_xml_span_eq(in, tok.name_off, tok.name_len, "dict")) {
                            break;
                        }
                        size_t ekey_off = 0u, ekey_len = 0u;
                        if (!garnet_xml_read_key_span(in, in_len, &pos, &tok, &ekey_off, &ekey_len)) {
                            return GARNET_PLIST_PATCH_INVALID_PLIST;
                        }
                        garnet_xml_tok_t eval;
                        if (!garnet_xml_next_tag(in, in_len, &pos, &eval, true) || eval.kind == GARNET_XML_EOF) {
                            return GARNET_PLIST_PATCH_INVALID_PLIST;
                        }
                        if (garnet_xml_span_eq(in, ekey_off, ekey_len, "Enabled") &&
                            eval.kind == GARNET_XML_EMPTY &&
                            garnet_xml_span_eq(in, eval.name_off, eval.name_len, "true")) {
                            has_enabled_true = true;
                            enabled_start = eval.start;
                            enabled_end = eval.end;
                        } else if (garnet_xml_span_eq(in, ekey_off, ekey_len, "BundlePath")) {
                            if (eval.kind == GARNET_XML_OPEN &&
                                garnet_xml_span_eq(in, eval.name_off, eval.name_len, "string")) {
                                size_t close_start = 0u;
                                if (!garnet_xml_consume_close(in, in_len, &pos, (const uint8_t *)"string", 6u, &close_start)) {
                                    return GARNET_PLIST_PATCH_INVALID_PLIST;
                                }
                                bundle_off = eval.end;
                                bundle_len = (close_start >= eval.end) ? (close_start - eval.end) : 0u;
                            } else if (!garnet_xml_skip_value(in, in_len, &pos, &eval)) {
                                return GARNET_PLIST_PATCH_INVALID_PLIST;
                            }
                        } else if (garnet_xml_span_eq(in, ekey_off, ekey_len, "PlistPath")) {
                            if (eval.kind == GARNET_XML_OPEN &&
                                garnet_xml_span_eq(in, eval.name_off, eval.name_len, "string")) {
                                size_t close_start = 0u;
                                if (!garnet_xml_consume_close(in, in_len, &pos, (const uint8_t *)"string", 6u, &close_start)) {
                                    return GARNET_PLIST_PATCH_INVALID_PLIST;
                                }
                                plist_off = eval.end;
                                plist_len = (close_start >= eval.end) ? (close_start - eval.end) : 0u;
                            } else if (!garnet_xml_skip_value(in, in_len, &pos, &eval)) {
                                return GARNET_PLIST_PATCH_INVALID_PLIST;
                            }
                        } else {
                            if (!garnet_xml_skip_value(in, in_len, &pos, &eval)) {
                                return GARNET_PLIST_PATCH_INVALID_PLIST;
                            }
                        }
                    }

                    if (has_enabled_true && bundle_len > 0u) {
                        static const uint8_t kDefaultPlist[] = "Contents/Info.plist";
                        const uint8_t *pp = (plist_len > 0u) ? (in + plist_off) : kDefaultPlist;
                        const size_t pp_len = (plist_len > 0u) ? plist_len : (sizeof(kDefaultPlist) - 1u);
                        if (!exists_fn(ctx, in + bundle_off, bundle_len, pp, pp_len)) {
                            if (enabled_start < cursor || enabled_end > in_len) {
                                return GARNET_PLIST_PATCH_INVALID_PLIST;
                            }
                            if (!garnet_xml_copy_bytes(out, out_cap, &dst_pos, in + cursor, enabled_start - cursor) ||
                                !garnet_xml_copy_cstr(out, out_cap, &dst_pos, "<false/>")) {
                                return GARNET_PLIST_PATCH_BUFFER_TOO_SMALL;
                            }
                            cursor = enabled_end;
                            disabled_count++;
                        }
                    }
                }
            }
        }
    } else {
        return GARNET_PLIST_PATCH_INVALID_PLIST;
    }

    if (!garnet_xml_next_tag(in, in_len, &pos, &tok, true) ||
        tok.kind != GARNET_XML_CLOSE ||
        !garnet_xml_span_eq(in, tok.name_off, tok.name_len, "plist")) {
        return GARNET_PLIST_PATCH_INVALID_PLIST;
    }
    if (!garnet_xml_next_tag(in, in_len, &pos, &tok, true) || tok.kind != GARNET_XML_EOF) {
        return GARNET_PLIST_PATCH_INVALID_PLIST;
    }

    if (!garnet_xml_copy_bytes(out, out_cap, &dst_pos, in + cursor, in_len - cursor)) {
        return GARNET_PLIST_PATCH_BUFFER_TOO_SMALL;
    }
    if (dst_pos > GARNET_PLIST_MAX_BYTES) {
        return GARNET_PLIST_PATCH_BUFFER_TOO_SMALL;
    }
    if (!garnet_recover_validate_plist_bytes(out, dst_pos)) {
        return GARNET_PLIST_PATCH_INVALID_PLIST;
    }

    *out_len = dst_pos;
    if (out_disabled_count != NULL) {
        *out_disabled_count = disabled_count;
    }
    return GARNET_PLIST_PATCH_OK;
}

/* Replacing config.plist. FAT has no atomic replace and UEFI refuses to rename onto an existing
 * file, so: write and verify config.plist.new, delete the old file, rename. */
typedef enum garnet_config_file {
    GARNET_CONFIG_LIVE = 0,
    GARNET_CONFIG_NEW = 1
} garnet_config_file_t;

typedef struct {
    bool (*write_file)(void *ctx, garnet_config_file_t file, const uint8_t *data, size_t len);
    bool (*matches)(void *ctx, garnet_config_file_t file, const uint8_t *data, size_t len);
    bool (*remove)(void *ctx, garnet_config_file_t file);
    bool (*rename_new_to_live)(void *ctx);
} garnet_config_ops_t;

typedef enum garnet_replace_result {
    GARNET_REPLACE_OK = 0,
    GARNET_REPLACE_UNCHANGED = 1,      /* config.plist was not touched */
    GARNET_REPLACE_ROLLED_BACK = 2,    /* the previous contents were written back and verified */
    GARNET_REPLACE_NO_VALID_CONFIG = 3 /* config.plist.new is kept; the ESP needs a manual fix */
} garnet_replace_result_t;

static inline garnet_replace_result_t garnet_recover_replace_config(
    const garnet_config_ops_t *ops,
    void *ctx,
    const uint8_t *next,
    size_t next_len,
    const uint8_t *previous,
    size_t previous_len
) {
    if (!ops->write_file(ctx, GARNET_CONFIG_NEW, next, next_len) ||
        !ops->matches(ctx, GARNET_CONFIG_NEW, next, next_len)) {
        (void)ops->remove(ctx, GARNET_CONFIG_NEW);
        return GARNET_REPLACE_UNCHANGED;
    }
    if (!ops->remove(ctx, GARNET_CONFIG_LIVE)) {
        if (ops->matches(ctx, GARNET_CONFIG_LIVE, previous, previous_len)) {
            (void)ops->remove(ctx, GARNET_CONFIG_NEW);
            return GARNET_REPLACE_UNCHANGED;
        }
    } else if (ops->rename_new_to_live(ctx) && ops->matches(ctx, GARNET_CONFIG_LIVE, next, next_len)) {
        return GARNET_REPLACE_OK;
    }
    if (ops->write_file(ctx, GARNET_CONFIG_LIVE, next, next_len) &&
        ops->matches(ctx, GARNET_CONFIG_LIVE, next, next_len)) {
        (void)ops->remove(ctx, GARNET_CONFIG_NEW);
        return GARNET_REPLACE_OK;
    }
    if (ops->write_file(ctx, GARNET_CONFIG_LIVE, previous, previous_len) &&
        ops->matches(ctx, GARNET_CONFIG_LIVE, previous, previous_len)) {
        (void)ops->remove(ctx, GARNET_CONFIG_NEW);
        return GARNET_REPLACE_ROLLED_BACK;
    }
    return GARNET_REPLACE_NO_VALID_CONFIG;
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_RECOVER_PURE_H */
