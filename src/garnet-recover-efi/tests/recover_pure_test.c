#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "garnet_recover_pure.h"

static int g_failures = 0;

static void expect_true(bool cond, const char *msg) {
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", msg);
        g_failures++;
    }
}

static void expect_str(const char *got, const char *want, const char *msg) {
    if (strcmp(got, want) != 0) {
        fprintf(stderr, "FAIL: %s\n  got : '%s'\n  want: '%s'\n", msg, got, want);
        g_failures++;
    }
}

static void test_empty_and_null_boot_args(void) {
    char out[GARNET_BOOT_ARGS_BUF_SIZE];
    size_t out_len = 999u;

    expect_true(garnet_recover_build_safe_boot_args(NULL, 0u, out, sizeof(out), &out_len), "NULL input succeeds");
    expect_str(out, GARNET_DISABLE_BOOT_ARGS, "NULL input emits disable flags");
    expect_true(out_len == strlen(GARNET_DISABLE_BOOT_ARGS), "NULL input exact out_len");

    expect_true(garnet_recover_build_safe_boot_args("   \t\r\n ", 7u, out, sizeof(out), &out_len), "whitespace-only succeeds");
    expect_str(out, GARNET_DISABLE_BOOT_ARGS, "whitespace-only emits disable flags");
}

static void test_strip_and_preserve_tokens(void) {
    char out[GARNET_BOOT_ARGS_BUF_SIZE];
    size_t out_len = 0u;
    const char *raw = "-v keepsyms=1 garnet=1 garnet-stage=17 garnet-aux=1 garnet-rebar-compat=1 garnet-full-bar=1 amfi=0x80 agdpmod=pikera";

    expect_true(garnet_recover_build_safe_boot_args(raw, strlen(raw), out, sizeof(out), &out_len), "standard input succeeds");
    expect_str(
        out,
        "-v keepsyms=1 garnet-stage=17 garnet-rebar-compat=1 garnet-full-bar=1 amfi=0x80 agdpmod=pikera garnet=0 garnet-aux=0",
        "strips only garnet= and garnet-aux=, keeping garnet-rebar-compat= intact for Full-BAR safe boot"
    );
    expect_true(out_len == strlen(out), "out_len matches strlen");
}

static void test_embedded_nul_and_duplicates(void) {
    char out[GARNET_BOOT_ARGS_BUF_SIZE];
    size_t out_len = 0u;
    const char raw[] = "garnet=1 -v garnet=0 garnet-aux=2\0GARBAGE_AFTER_NUL";

    expect_true(garnet_recover_build_safe_boot_args(raw, sizeof(raw), out, sizeof(out), &out_len), "embedded NUL succeeds");
    expect_str(out, "-v garnet=0 garnet-aux=0", "stops at NUL and deduplicates stripped tokens");
}

static void test_buffer_overflow_refused(void) {
    char tiny[16];
    size_t out_len = 42u;
    expect_true(!garnet_recover_build_safe_boot_args("-v", 2u, tiny, sizeof(tiny), &out_len), "tiny buffer fails cleanly");
    expect_true(tiny[0] == '\0', "tiny buffer cleared on failure");

    char huge[1200];
    memset(huge, 'a', sizeof(huge));
    huge[sizeof(huge) - 1u] = '\0';
    char out[GARNET_BOOT_ARGS_BUF_SIZE];
    expect_true(!garnet_recover_build_safe_boot_args(huge, sizeof(huge), out, sizeof(out), &out_len), "oversized input refused");
    expect_true(out[0] == '\0', "oversized output cleared");
}

static void test_exact_max_boundary(void) {
    const size_t disable_len = strlen(GARNET_DISABLE_BOOT_ARGS);
    const size_t prefix_len = GARNET_BOOT_ARGS_MAX - disable_len - 1u; /* room for 1 space */
    char in[GARNET_BOOT_ARGS_BUF_SIZE];
    memset(in, 'x', prefix_len);
    in[prefix_len] = '\0';

    char out[GARNET_BOOT_ARGS_BUF_SIZE];
    size_t out_len = 0u;
    expect_true(garnet_recover_build_safe_boot_args(in, prefix_len, out, sizeof(out), &out_len), "exact 1023-byte boundary fits");
    expect_true(out_len == GARNET_BOOT_ARGS_MAX, "exact 1023-byte out_len");

    /* Adding 1 more byte must fail cleanly without overflow */
    in[prefix_len] = 'y';
    in[prefix_len + 1u] = '\0';
    expect_true(!garnet_recover_build_safe_boot_args(in, prefix_len + 1u, out, sizeof(out), &out_len), "1024-byte result refused");
}

static void test_key_decoding(void) {
    expect_true(garnet_recover_decode_key(0u, (uint16_t)'1') == GARNET_MENU_SAFE_BOOT_ONCE, "key 1 -> safe boot once");
    expect_true(garnet_recover_decode_key(0u, (uint16_t)'2') == GARNET_MENU_SAFE_BOOT_UNINSTALL, "key 2 -> uninstall");
    expect_true(garnet_recover_decode_key(0u, (uint16_t)'3') == GARNET_MENU_SAFE_MODE_NO_AUXKC, "key 3 -> emergency safe mode (-x)");
    expect_true(garnet_recover_decode_key(GARNET_EFI_SCAN_ESC, 0u) == GARNET_MENU_CANCEL, "EFI SCAN_ESC -> cancel");
    expect_true(garnet_recover_decode_key(0u, 0x001Bu) == GARNET_MENU_CANCEL, "ASCII ESC -> cancel");
    expect_true(garnet_recover_decode_key(0u, (uint16_t)'q') == GARNET_MENU_CANCEL, "q -> cancel");
    expect_true(garnet_recover_decode_key(0u, (uint16_t)'Q') == GARNET_MENU_CANCEL, "Q -> cancel");
    expect_true(garnet_recover_decode_key(0u, (uint16_t)'4') == GARNET_MENU_FORCE_SMALL_BAR, "key 4 -> Small-BAR fallback");
    expect_true(garnet_recover_decode_key(0u, (uint16_t)'5') == GARNET_MENU_IGNORE, "other key ignored");
    expect_true(garnet_recover_decode_key(0x0001u, 0u) == GARNET_MENU_IGNORE, "arrow scan code ignored");
}

static void test_emergency_safe_mode_boot_args(void) {
    char out[GARNET_BOOT_ARGS_BUF_SIZE];
    size_t out_len = 0u;
    const char *raw = "-v -x keepsyms=1 garnet=1 -xflag garnet-aux=1";

    expect_true(garnet_recover_build_safe_mode_boot_args(NULL, 0u, out, sizeof(out), &out_len), "NULL safe-mode succeeds");
    expect_str(out, GARNET_SAFE_MODE_BOOT_ARGS, "NULL safe-mode emits -x disable flags");

    expect_true(garnet_recover_build_safe_mode_boot_args(raw, strlen(raw), out, sizeof(out), &out_len), "safe-mode strips duplicate -x");
    expect_str(
        out,
        "-v keepsyms=1 -xflag -x garnet=0 garnet-aux=0",
        "deduplicates exact -x without touching -xflag"
    );
    expect_true(out_len == strlen(out), "safe-mode out_len matches strlen");
}

static void fill_plist(uint8_t *buf, size_t len, const char *prefix, const char *suffix) {
    memset(buf, 'x', len);
    const size_t prefix_len = strlen(prefix);
    const size_t suffix_len = strlen(suffix);
    memcpy(buf, prefix, prefix_len);
    memcpy(buf + len - suffix_len, suffix, suffix_len);
}

static void test_plist_validation(void) {
    expect_true(strcmp(GARNET_WATCHDOG_VAR_NAME, "GarnetBootWatchdog") == 0, "watchdog variable name");
    expect_true(strcmp(GARNET_ESP_STATUS_VAR_NAME, "GarnetRecoverEspStatus") == 0, "ESP status variable name");
    expect_true(strcmp(GARNET_ESP_STATUS_RESTORED, "restored") == 0, "restored status");
    expect_true(strcmp(GARNET_ESP_STATUS_SKIPPED_NO_BACKUP, "skipped-no-backup") == 0, "skipped-no-backup status");
    expect_true(strcmp(GARNET_ESP_STATUS_SKIPPED_INVALID_BACKUP, "skipped-invalid-backup") == 0, "skipped-invalid-backup status");
    expect_true(strcmp(GARNET_ESP_STATUS_ERROR, "error") == 0, "error status");
    expect_true(GARNET_PLIST_MIN_BYTES == 64u, "minimum plist size");
    expect_true(GARNET_PLIST_MAX_BYTES == 4u * 1024u * 1024u, "maximum plist size");

    uint8_t buf[256];
    fill_plist(buf, 128u, "<?xml version=\"1.0\"?><plist version=\"1.0\">", "</plist>");
    expect_true(garnet_recover_validate_plist_bytes(buf, 128u), "valid plist envelope");
    fill_plist(buf, GARNET_PLIST_MIN_BYTES, "<plist version=\"1.0\">", "</plist>");
    expect_true(garnet_recover_validate_plist_bytes(buf, GARNET_PLIST_MIN_BYTES), "valid at minimum size");
    expect_true(!garnet_recover_validate_plist_bytes(NULL, 128u), "NULL buffer rejected");
    expect_true(!garnet_recover_validate_plist_bytes(buf, 63u), "63 bytes rejected");
    expect_true(!garnet_recover_validate_plist_bytes(buf, GARNET_PLIST_MAX_BYTES + 1u), "over 4 MiB rejected");

    fill_plist(buf, 128u, "<?xml version=\"1.0\"?><plist version=\"1.0\">", "</plist>");
    buf[64] = 0u;
    expect_true(!garnet_recover_validate_plist_bytes(buf, 128u), "embedded NUL rejected");

    fill_plist(buf, 128u, "<?xml version=\"1.0\"?><dict>", "</dict>");
    expect_true(!garnet_recover_validate_plist_bytes(buf, 128u), "missing <plist rejected");

    fill_plist(buf, 128u, "<?xml version=\"1.0\"?><plist version=\"1.0\">", "</array>");
    expect_true(!garnet_recover_validate_plist_bytes(buf, 128u), "missing </plist> rejected");

    fill_plist(buf, 128u, "</plist><plist version=\"1.0\">", "</plist>");
    expect_true(!garnet_recover_validate_plist_bytes(buf, 128u), "close before open rejected");

    fill_plist(buf, 128u, "<?xml version=\"1.0\"?><plist version=\"1.0\">", "</plist>");
    memcpy(buf, "<plist", 6u);
    expect_true(garnet_recover_validate_plist_bytes(buf, 128u), "compact envelope accepted");

    fill_plist(buf, 128u, "<?xml version=\"1.0\"?><plist version=\"1.0\">", "</plist>");
    buf[127] = 0u;
    expect_true(!garnet_recover_validate_plist_bytes(buf, 128u), "NUL at last byte rejected");
}

static void expect_bytes(const uint8_t *got, size_t got_len, const char *want, const char *msg) {
    const size_t want_len = strlen(want);
    if (got_len != want_len || memcmp(got, want, want_len) != 0) {
        fprintf(stderr, "FAIL: %s\n  got (%zu): '%.*s'\n  want(%zu): '%s'\n",
                msg, got_len, (int)got_len, (const char *)got, want_len, want);
        g_failures++;
    }
}

static void test_small_bar_patch_replace_and_preserve(void) {
    /* Realistic OpenCore config.plist with comments, decoy strings, ACPI/Kernel/UEFI sections,
     * and UEFI -> Quirks -> ResizeGpuBars = -1 which MUST remain untouched. */
    const char *in =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n"
        "<dict>\n"
        "\t<!-- Decoy comment: <key>Booter</key><dict><key>Quirks</key><dict><key>ResizeAppleGpuBars</key><integer>-1</integer></dict></dict> -->\n"
        "\t<key>ACPI</key>\n"
        "\t<dict>\n"
        "\t\t<key>Add</key>\n"
        "\t\t<array>\n"
        "\t\t\t<dict>\n"
        "\t\t\t\t<key>Comment</key>\n"
        "\t\t\t\t<string>ResizeAppleGpuBars decoy string</string>\n"
        "\t\t\t\t<key>Enabled</key>\n"
        "\t\t\t\t<true/>\n"
        "\t\t\t</dict>\n"
        "\t\t</array>\n"
        "\t</dict>\n"
        "\t<key>Booter</key>\n"
        "\t<dict>\n"
        "\t\t<key>MmioWhitelist</key>\n"
        "\t\t<array/>\n"
        "\t\t<key>Quirks</key>\n"
        "\t\t<dict>\n"
        "\t\t\t<key>AllowRelocationBlock</key>\n"
        "\t\t\t<false/>\n"
        "\t\t\t<!-- Keep this comment intact -->\n"
        "\t\t\t<key>ResizeAppleGpuBars</key>\n"
        "\t\t\t<integer>-1</integer>\n"
        "\t\t\t<key>SetupVirtualMap</key>\n"
        "\t\t\t<true/>\n"
        "\t\t</dict>\n"
        "\t</dict>\n"
        "\t<key>NVRAM</key>\n"
        "\t<dict>\n"
        "\t\t<key>Add</key>\n"
        "\t\t<dict>\n"
        "\t\t\t<key>7C436110-AB2A-4BBB-A880-FE41995C9F82</key>\n"
        "\t\t\t<dict>\n"
        "\t\t\t\t<key>csr-active-config</key>\n"
        "\t\t\t\t<data>AAAAAA==</data>\n"
        "\t\t\t</dict>\n"
        "\t\t</dict>\n"
        "\t</dict>\n"
        "\t<key>UEFI</key>\n"
        "\t<dict>\n"
        "\t\t<key>Quirks</key>\n"
        "\t\t<dict>\n"
        "\t\t\t<key>ResizeAppleGpuBars</key>\n"
        "\t\t\t<integer>-1</integer>\n"
        "\t\t\t<key>ResizeGpuBars</key>\n"
        "\t\t\t<integer>-1</integer>\n"
        "\t\t</dict>\n"
        "\t</dict>\n"
        "</dict>\n"
        "</plist>\n";

    const char *want =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n"
        "<dict>\n"
        "\t<!-- Decoy comment: <key>Booter</key><dict><key>Quirks</key><dict><key>ResizeAppleGpuBars</key><integer>-1</integer></dict></dict> -->\n"
        "\t<key>ACPI</key>\n"
        "\t<dict>\n"
        "\t\t<key>Add</key>\n"
        "\t\t<array>\n"
        "\t\t\t<dict>\n"
        "\t\t\t\t<key>Comment</key>\n"
        "\t\t\t\t<string>ResizeAppleGpuBars decoy string</string>\n"
        "\t\t\t\t<key>Enabled</key>\n"
        "\t\t\t\t<true/>\n"
        "\t\t\t</dict>\n"
        "\t\t</array>\n"
        "\t</dict>\n"
        "\t<key>Booter</key>\n"
        "\t<dict>\n"
        "\t\t<key>MmioWhitelist</key>\n"
        "\t\t<array/>\n"
        "\t\t<key>Quirks</key>\n"
        "\t\t<dict>\n"
        "\t\t\t<key>AllowRelocationBlock</key>\n"
        "\t\t\t<false/>\n"
        "\t\t\t<!-- Keep this comment intact -->\n"
        "\t\t\t<key>ResizeAppleGpuBars</key>\n"
        "\t\t\t<integer>0</integer>\n"
        "\t\t\t<key>SetupVirtualMap</key>\n"
        "\t\t\t<true/>\n"
        "\t\t</dict>\n"
        "\t</dict>\n"
        "\t<key>NVRAM</key>\n"
        "\t<dict>\n"
        "\t\t<key>Add</key>\n"
        "\t\t<dict>\n"
        "\t\t\t<key>7C436110-AB2A-4BBB-A880-FE41995C9F82</key>\n"
        "\t\t\t<dict>\n"
        "\t\t\t\t<key>csr-active-config</key>\n"
        "\t\t\t\t<data>AAAAAA==</data>\n"
        "\t\t\t</dict>\n"
        "\t\t</dict>\n"
        "\t</dict>\n"
        "\t<key>UEFI</key>\n"
        "\t<dict>\n"
        "\t\t<key>Quirks</key>\n"
        "\t\t<dict>\n"
        "\t\t\t<key>ResizeAppleGpuBars</key>\n"
        "\t\t\t<integer>-1</integer>\n"
        "\t\t\t<key>ResizeGpuBars</key>\n"
        "\t\t\t<integer>-1</integer>\n"
        "\t\t</dict>\n"
        "\t</dict>\n"
        "</dict>\n"
        "</plist>\n";

    uint8_t out[4096];
    size_t out_len = 0u;
    garnet_plist_patch_status_t st = garnet_recover_patch_small_bar_plist(
        (const uint8_t *)in, strlen(in), out, sizeof(out), &out_len
    );
    expect_true(st == GARNET_PLIST_PATCH_OK, "-1 -> 0 patches cleanly");
    expect_bytes(out, out_len, want, "-1 -> 0 preserves all surrounding XML and UEFI.Quirks verbatim");

    /* Idempotent second pass: 0 -> ALREADY_ZERO with identical bytes. */
    uint8_t out2[4096];
    size_t out2_len = 0u;
    st = garnet_recover_patch_small_bar_plist(out, out_len, out2, sizeof(out2), &out2_len);
    expect_true(st == GARNET_PLIST_PATCH_ALREADY_ZERO, "second pass is idempotent ALREADY_ZERO");
    expect_bytes(out2, out2_len, want, "idempotent 0 -> 0 preserves exact bytes");

    /* Positive non-zero value (10 -> 0) and whitespace-padded -1. */
    const char *pos10 =
        "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict>"
        "<key>Booter</key><dict><key>Quirks</key><dict>"
        "<key>ResizeAppleGpuBars</key><integer> 10 </integer>"
        "</dict></dict></dict></plist>";
    const char *pos10_want =
        "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict>"
        "<key>Booter</key><dict><key>Quirks</key><dict>"
        "<key>ResizeAppleGpuBars</key><integer>0</integer>"
        "</dict></dict></dict></plist>";
    st = garnet_recover_patch_small_bar_plist(
        (const uint8_t *)pos10, strlen(pos10), out, sizeof(out), &out_len
    );
    expect_true(st == GARNET_PLIST_PATCH_OK, "10 -> 0 succeeds");
    expect_bytes(out, out_len, pos10_want, "10 -> 0 exact output");

    /* Whitespace-padded 0 is already zero. */
    const char *ws0 =
        "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict>"
        "<key>Booter</key><dict><key>Quirks</key><dict>"
        "<key>ResizeAppleGpuBars</key><integer> 0 </integer>"
        "</dict></dict></dict></plist>";
    st = garnet_recover_patch_small_bar_plist(
        (const uint8_t *)ws0, strlen(ws0), out, sizeof(out), &out_len
    );
    expect_true(st == GARNET_PLIST_PATCH_ALREADY_ZERO, "whitespace-padded 0 reports ALREADY_ZERO");
    expect_bytes(out, out_len, ws0, "whitespace-padded 0 leaves bytes unchanged");

    /* UTF-8 BOM preserved verbatim across patch. */
    const char *bom_in =
        "\xEF\xBB\xBF<?xml version=\"1.0\"?><plist version=\"1.0\"><dict>"
        "<key>Booter</key><dict><key>Quirks</key><dict>"
        "<key>ResizeAppleGpuBars</key><integer>-1</integer>"
        "</dict></dict></dict></plist>";
    const char *bom_want =
        "\xEF\xBB\xBF<?xml version=\"1.0\"?><plist version=\"1.0\"><dict>"
        "<key>Booter</key><dict><key>Quirks</key><dict>"
        "<key>ResizeAppleGpuBars</key><integer>0</integer>"
        "</dict></dict></dict></plist>";
    st = garnet_recover_patch_small_bar_plist(
        (const uint8_t *)bom_in, strlen(bom_in), out, sizeof(out), &out_len
    );
    expect_true(st == GARNET_PLIST_PATCH_OK, "UTF-8 BOM plist patches cleanly");
    expect_bytes(out, out_len, bom_want, "UTF-8 BOM preserved verbatim");
}

static void test_small_bar_patch_missing_key_insertions(void) {
    uint8_t out[4096];
    uint8_t out2[4096];
    size_t out_len = 0u;
    size_t out2_len = 0u;

    /* 1. Missing ResizeAppleGpuBars in populated Booter -> Quirks (tabs + LF). */
    const char *missing_key =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<plist version=\"1.0\">\n"
        "<dict>\n"
        "\t<key>Booter</key>\n"
        "\t<dict>\n"
        "\t\t<key>Quirks</key>\n"
        "\t\t<dict>\n"
        "\t\t\t<key>AllowRelocationBlock</key>\n"
        "\t\t\t<false/>\n"
        "\t\t</dict>\n"
        "\t</dict>\n"
        "</dict>\n"
        "</plist>\n";
    const char *missing_key_want =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<plist version=\"1.0\">\n"
        "<dict>\n"
        "\t<key>Booter</key>\n"
        "\t<dict>\n"
        "\t\t<key>Quirks</key>\n"
        "\t\t<dict>\n"
        "\t\t\t<key>AllowRelocationBlock</key>\n"
        "\t\t\t<false/>\n"
        "\t\t\t<key>ResizeAppleGpuBars</key>\n"
        "\t\t\t<integer>0</integer>\n"
        "\t\t</dict>\n"
        "\t</dict>\n"
        "</dict>\n"
        "</plist>\n";
    garnet_plist_patch_status_t st = garnet_recover_patch_small_bar_plist(
        (const uint8_t *)missing_key, strlen(missing_key), out, sizeof(out), &out_len
    );
    expect_true(st == GARNET_PLIST_PATCH_OK, "missing key inserted into Booter->Quirks");
    expect_bytes(out, out_len, missing_key_want, "inserted key matches sibling tab indentation and LF");
    st = garnet_recover_patch_small_bar_plist(out, out_len, out2, sizeof(out2), &out2_len);
    expect_true(st == GARNET_PLIST_PATCH_ALREADY_ZERO, "inserted key is idempotent on second pass");

    /* 2. Missing key with CRLF + spaces indentation. */
    const char *crlf_in =
        "<?xml version=\"1.0\"?>\r\n"
        "<plist version=\"1.0\">\r\n"
        "<dict>\r\n"
        "  <key>Booter</key>\r\n"
        "  <dict>\r\n"
        "    <key>Quirks</key>\r\n"
        "    <dict>\r\n"
        "      <key>SetupVirtualMap</key>\r\n"
        "      <true/>\r\n"
        "    </dict>\r\n"
        "  </dict>\r\n"
        "</dict>\r\n"
        "</plist>\r\n";
    const char *crlf_want =
        "<?xml version=\"1.0\"?>\r\n"
        "<plist version=\"1.0\">\r\n"
        "<dict>\r\n"
        "  <key>Booter</key>\r\n"
        "  <dict>\r\n"
        "    <key>Quirks</key>\r\n"
        "    <dict>\r\n"
        "      <key>SetupVirtualMap</key>\r\n"
        "      <true/>\r\n"
        "      <key>ResizeAppleGpuBars</key>\r\n"
        "      <integer>0</integer>\r\n"
        "    </dict>\r\n"
        "  </dict>\r\n"
        "</dict>\r\n"
        "</plist>\r\n";
    st = garnet_recover_patch_small_bar_plist(
        (const uint8_t *)crlf_in, strlen(crlf_in), out, sizeof(out), &out_len
    );
    expect_true(st == GARNET_PLIST_PATCH_OK, "CRLF missing key insert succeeds");
    expect_bytes(out, out_len, crlf_want, "CRLF + space indentation preserved");

    /* 3. Self-closing empty Booter -> Quirks <dict/>. */
    const char *empty_quirks =
        "<?xml version=\"1.0\"?>\n"
        "<plist version=\"1.0\">\n"
        "<dict>\n"
        "\t<key>Booter</key>\n"
        "\t<dict>\n"
        "\t\t<key>Quirks</key>\n"
        "\t\t<dict/>\n"
        "\t</dict>\n"
        "</dict>\n"
        "</plist>\n";
    st = garnet_recover_patch_small_bar_plist(
        (const uint8_t *)empty_quirks, strlen(empty_quirks), out, sizeof(out), &out_len
    );
    expect_true(st == GARNET_PLIST_PATCH_OK, "empty Quirks <dict/> expanded");
    st = garnet_recover_patch_small_bar_plist(out, out_len, out2, sizeof(out2), &out2_len);
    expect_true(st == GARNET_PLIST_PATCH_ALREADY_ZERO, "expanded empty Quirks re-parses as ALREADY_ZERO");

    /* 4. Missing Quirks dict inside Booter dict. */
    const char *missing_quirks =
        "<?xml version=\"1.0\"?>\n"
        "<plist version=\"1.0\">\n"
        "<dict>\n"
        "\t<key>Booter</key>\n"
        "\t<dict>\n"
        "\t\t<key>MmioWhitelist</key>\n"
        "\t\t<array/>\n"
        "\t</dict>\n"
        "</dict>\n"
        "</plist>\n";
    st = garnet_recover_patch_small_bar_plist(
        (const uint8_t *)missing_quirks, strlen(missing_quirks), out, sizeof(out), &out_len
    );
    expect_true(st == GARNET_PLIST_PATCH_OK, "missing Quirks dict inserted inside Booter");
    st = garnet_recover_patch_small_bar_plist(out, out_len, out2, sizeof(out2), &out2_len);
    expect_true(st == GARNET_PLIST_PATCH_ALREADY_ZERO, "inserted Quirks dict re-parses as ALREADY_ZERO");

    /* 5. Empty self-closing Booter <dict/>. */
    const char *empty_booter =
        "<?xml version=\"1.0\"?>\n"
        "<plist version=\"1.0\">\n"
        "<dict>\n"
        "\t<key>Booter</key>\n"
        "\t<dict/>\n"
        "</dict>\n"
        "</plist>\n";
    st = garnet_recover_patch_small_bar_plist(
        (const uint8_t *)empty_booter, strlen(empty_booter), out, sizeof(out), &out_len
    );
    expect_true(st == GARNET_PLIST_PATCH_OK, "empty Booter <dict/> expanded");
    st = garnet_recover_patch_small_bar_plist(out, out_len, out2, sizeof(out2), &out2_len);
    expect_true(st == GARNET_PLIST_PATCH_ALREADY_ZERO, "expanded empty Booter re-parses as ALREADY_ZERO");

    /* 6. Minified single-line XML without newlines. */
    const char *minified =
        "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict>"
        "<key>Booter</key><dict><key>Quirks</key><dict><key>SetupVirtualMap</key><true/></dict></dict>"
        "</dict></plist>";
    const char *minified_want =
        "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict>"
        "<key>Booter</key><dict><key>Quirks</key><dict><key>SetupVirtualMap</key><true/>"
        "<key>ResizeAppleGpuBars</key><integer>0</integer></dict></dict>"
        "</dict></plist>";
    st = garnet_recover_patch_small_bar_plist(
        (const uint8_t *)minified, strlen(minified), out, sizeof(out), &out_len
    );
    expect_true(st == GARNET_PLIST_PATCH_OK, "minified missing key insert succeeds");
    expect_bytes(out, out_len, minified_want, "minified insert stays compact and valid");
}

static void test_small_bar_patch_fail_closed(void) {
    uint8_t out[4096];
    size_t out_len = 99u;

    /* Missing Booter key in valid plist (e.g. non-OpenCore Info.plist). */
    const char *no_booter =
        "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict>"
        "<key>CFBundleIdentifier</key><string>org.garnet.test</string>"
        "</dict></plist>";
    expect_true(
        garnet_recover_patch_small_bar_plist(
            (const uint8_t *)no_booter, strlen(no_booter), out, sizeof(out), &out_len
        ) == GARNET_PLIST_PATCH_MISSING_BOOTER && out_len == 0u,
        "missing Booter returns MISSING_BOOTER"
    );

    const char *empty_root =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\">\n<dict/>\n</plist>\n";
    expect_true(
        garnet_recover_patch_small_bar_plist(
            (const uint8_t *)empty_root, strlen(empty_root), out, sizeof(out), &out_len
        ) == GARNET_PLIST_PATCH_MISSING_BOOTER,
        "empty root <dict/> returns MISSING_BOOTER"
    );

    /* Malformed XML cases must all return INVALID_PLIST. */
    const char *bad_cases[] = {
        /* Unclosed dict */
        "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>Booter</key><dict><key>Quirks</key><dict><key>ResizeAppleGpuBars</key><integer>-1</integer></dict></dict></plist>",
        /* Mismatched close tag after Booter */
        "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>Booter</key><dict><key>Quirks</key><dict><key>ResizeAppleGpuBars</key><integer>-1</integer></dict></dict><key>UEFI</key><array></dict></dict></plist>",
        /* Unterminated comment */
        "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><!-- unterminated <key>Booter</key><dict/></dict></plist>",
        /* Non-integer ResizeAppleGpuBars (<string>) */
        "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>Booter</key><dict><key>Quirks</key><dict><key>ResizeAppleGpuBars</key><string>-1</string></dict></dict></dict></plist>",
        /* Self-closing empty <integer/> */
        "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>Booter</key><dict><key>Quirks</key><dict><key>ResizeAppleGpuBars</key><integer/></dict></dict></dict></plist>",
        /* Non-numeric integer text */
        "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>Booter</key><dict><key>Quirks</key><dict><key>ResizeAppleGpuBars</key><integer>abc</integer></dict></dict></dict></plist>",
        /* Double minus integer text */
        "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>Booter</key><dict><key>Quirks</key><dict><key>ResizeAppleGpuBars</key><integer>--1</integer></dict></dict></dict></plist>",
        /* Duplicate ResizeAppleGpuBars key */
        "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>Booter</key><dict><key>Quirks</key><dict><key>ResizeAppleGpuBars</key><integer>-1</integer><key>ResizeAppleGpuBars</key><integer>0</integer></dict></dict></dict></plist>",
        /* Duplicate Quirks key */
        "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>Booter</key><dict><key>Quirks</key><dict/><key>Quirks</key><dict/></dict></dict></plist>",
        /* Duplicate Booter key */
        "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>Booter</key><dict/><key>Booter</key><dict/></dict></plist>",
        /* Booter is not a dict */
        "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>Booter</key><array/></dict></plist>",
        /* Quirks is not a dict */
        "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>Booter</key><dict><key>Quirks</key><true/></dict></dict></plist>",
        /* Trailing garbage after </plist> */
        "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>Booter</key><dict><key>Quirks</key><dict><key>ResizeAppleGpuBars</key><integer>-1</integer></dict></dict></dict></plist>TRAILING",
        /* Garbage text inside dict */
        "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict>STRAY<key>Booter</key><dict><key>Quirks</key><dict><key>ResizeAppleGpuBars</key><integer>-1</integer></dict></dict></dict></plist>",
        /* Unclosed <integer> tag */
        "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>Booter</key><dict><key>Quirks</key><dict><key>ResizeAppleGpuBars</key><integer>-1</dict></dict></dict></plist>",
    };
    for (size_t i = 0u; i < sizeof(bad_cases) / sizeof(bad_cases[0]); ++i) {
        out_len = 77u;
        garnet_plist_patch_status_t st = garnet_recover_patch_small_bar_plist(
            (const uint8_t *)bad_cases[i], strlen(bad_cases[i]), out, sizeof(out), &out_len
        );
        expect_true(st == GARNET_PLIST_PATCH_INVALID_PLIST && out_len == 0u,
                    "malformed plist fails closed with INVALID_PLIST");
    }

    /* Undersized output buffer fails cleanly with BUFFER_TOO_SMALL. */
    const char *valid =
        "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict>"
        "<key>Booter</key><dict><key>Quirks</key><dict>"
        "<key>SetupVirtualMap</key><true/>"
        "</dict></dict></dict></plist>";
    expect_true(
        garnet_recover_patch_small_bar_plist(
            (const uint8_t *)valid, strlen(valid), out, strlen(valid) + 8u, &out_len
        ) == GARNET_PLIST_PATCH_BUFFER_TOO_SMALL,
        "undersized out_cap returns BUFFER_TOO_SMALL"
    );

    /* Aliasing / NULL guards. */
    expect_true(
        garnet_recover_patch_small_bar_plist(NULL, 128u, out, sizeof(out), &out_len) ==
        GARNET_PLIST_PATCH_INVALID_PLIST,
        "NULL input rejected"
    );
    expect_true(
        garnet_recover_patch_small_bar_plist((const uint8_t *)valid, strlen(valid), NULL, sizeof(out), &out_len) ==
        GARNET_PLIST_PATCH_INVALID_PLIST,
        "NULL output rejected"
    );
    memcpy(out, valid, strlen(valid));
    expect_true(
        garnet_recover_patch_small_bar_plist(out, strlen(valid), out, sizeof(out), &out_len) ==
        GARNET_PLIST_PATCH_INVALID_PLIST,
        "in == out aliasing rejected"
    );

    /* Excessive container nesting (> GARNET_XML_MAX_DEPTH) fails closed cleanly. */
    char deep[4096];
    size_t dp = 0u;
    const char *hdr = "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>A</key>";
    memcpy(deep + dp, hdr, strlen(hdr));
    dp += strlen(hdr);
    for (unsigned d = 0u; d < GARNET_XML_MAX_DEPTH + 4u; ++d) {
        memcpy(deep + dp, "<array>", 7u);
        dp += 7u;
    }
    for (unsigned d = 0u; d < GARNET_XML_MAX_DEPTH + 4u; ++d) {
        memcpy(deep + dp, "</array>", 8u);
        dp += 8u;
    }
    const char *ftr = "<key>Booter</key><dict/></dict></plist>";
    memcpy(deep + dp, ftr, strlen(ftr));
    dp += strlen(ftr);
    expect_true(
        garnet_recover_patch_small_bar_plist((const uint8_t *)deep, dp, out, sizeof(out), &out_len) ==
        GARNET_PLIST_PATCH_INVALID_PLIST,
        "excessive nesting depth fails closed"
    );
}

static bool test_kext_exists_lilu_only(
    void *ctx,
    const uint8_t *bundle_path,
    size_t bundle_path_len,
    const uint8_t *plist_path,
    size_t plist_path_len
) {
    (void)ctx;
    if (bundle_path_len == 9u && memcmp(bundle_path, "Lilu.kext", 9u) == 0 &&
        plist_path_len == 19u && memcmp(plist_path, "Contents/Info.plist", 19u) == 0) {
        return true;
    }
    if (bundle_path_len == 15u && memcmp(bundle_path, "VirtualSMC.kext", 15u) == 0 &&
        plist_path_len == 21u && memcmp(plist_path, "Contents/Custom.plist", 21u) == 0) {
        return true;
    }
    return false;
}

static void test_sanitize_missing_kexts(void) {
    const char *plist_with_missing =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<plist version=\"1.0\">\n"
        "<dict>\n"
        "\t<key>Kernel</key>\n"
        "\t<dict>\n"
        "\t\t<key>Add</key>\n"
        "\t\t<array>\n"
        "\t\t\t<dict>\n"
        "\t\t\t\t<key>BundlePath</key>\n"
        "\t\t\t\t<string>Lilu.kext</string>\n"
        "\t\t\t\t<key>Enabled</key>\n"
        "\t\t\t\t<true/>\n"
        "\t\t\t\t<key>PlistPath</key>\n"
        "\t\t\t\t<string>Contents/Info.plist</string>\n"
        "\t\t\t</dict>\n"
        "\t\t\t<dict>\n"
        "\t\t\t\t<key>Enabled</key>\n"
        "\t\t\t\t<true/>\n"
        "\t\t\t\t<key>BundlePath</key>\n"
        "\t\t\t\t<string>LegacyRDNA4.kext</string>\n"
        "\t\t\t</dict>\n"
        "\t\t\t<dict>\n"
        "\t\t\t\t<key>BundlePath</key>\n"
        "\t\t\t\t<string>VirtualSMC.kext</string>\n"
        "\t\t\t\t<key>Enabled</key>\n"
        "\t\t\t\t<true/>\n"
        "\t\t\t\t<key>PlistPath</key>\n"
        "\t\t\t\t<string>Contents/Custom.plist</string>\n"
        "\t\t\t</dict>\n"
        "\t\t\t<dict>\n"
        "\t\t\t\t<key>BundlePath</key>\n"
        "\t\t\t\t<string>AlreadyDisabled.kext</string>\n"
        "\t\t\t\t<key>Enabled</key>\n"
        "\t\t\t\t<false/>\n"
        "\t\t\t</dict>\n"
        "\t\t</array>\n"
        "\t</dict>\n"
        "</dict>\n"
        "</plist>\n";

    uint8_t out[4096];
    size_t out_len = 0u;
    size_t disabled = 0u;
    const garnet_plist_patch_status_t st = garnet_recover_sanitize_missing_kexts(
        (const uint8_t *)plist_with_missing,
        strlen(plist_with_missing),
        test_kext_exists_lilu_only,
        NULL,
        out,
        sizeof(out),
        &out_len,
        &disabled
    );
    expect_true(st == GARNET_PLIST_PATCH_OK, "sanitize missing kexts returns OK");
    expect_true(disabled == 1u, "exactly one missing enabled kext disabled");
    expect_true(out_len == strlen(plist_with_missing) + 1u, "output grows by 1 byte (<true/> -> <false/>)");
    out[out_len] = '\0';
    expect_true(strstr((const char *)out, "<string>Lilu.kext</string>\n\t\t\t\t<key>Enabled</key>\n\t\t\t\t<true/>") != NULL,
                "existing Lilu.kext stays enabled");
    expect_true(strstr((const char *)out, "<key>Enabled</key>\n\t\t\t\t<false/>\n\t\t\t\t<key>BundlePath</key>\n\t\t\t\t<string>LegacyRDNA4.kext</string>") != NULL,
                "missing enabled kext (Enabled before BundlePath) is disabled");
    expect_true(strstr((const char *)out, "<string>VirtualSMC.kext</string>\n\t\t\t\t<key>Enabled</key>\n\t\t\t\t<true/>") != NULL,
                "custom PlistPath existing kext stays enabled");

    /* Idempotency: second pass disables 0 and preserves bytes identically. */
    uint8_t out2[4096];
    size_t out2_len = 0u;
    size_t disabled2 = 99u;
    expect_true(
        garnet_recover_sanitize_missing_kexts(
            out, out_len, test_kext_exists_lilu_only, NULL, out2, sizeof(out2), &out2_len, &disabled2
        ) == GARNET_PLIST_PATCH_OK && disabled2 == 0u && out2_len == out_len && memcmp(out, out2, out_len) == 0,
        "sanitize missing kexts is byte-identical when all enabled kexts exist"
    );

    /* Small output buffer fails closed. */
    expect_true(
        garnet_recover_sanitize_missing_kexts(
            (const uint8_t *)plist_with_missing, strlen(plist_with_missing),
            test_kext_exists_lilu_only, NULL, out2, 64u, &out2_len, &disabled2
        ) == GARNET_PLIST_PATCH_BUFFER_TOO_SMALL,
        "undersized buffer rejected"
    );
}

/* In-memory model of the two files, with the failures a FAT driver can produce. */
typedef struct {
    const char *live;
    const char *fresh;
    bool fail_new_write, fail_remove, fail_rename, keep_on_remove;
    int fail_live_writes;
    bool lost_live; /* set if a moment without any complete config file occurs */
    char live_buf[64], fresh_buf[64];
} fake_esp_t;

static bool fake_write(void *ctx, garnet_config_file_t file, const uint8_t *data, size_t len) {
    fake_esp_t *esp = (fake_esp_t *)ctx;
    if (file == GARNET_CONFIG_NEW) {
        if (esp->fail_new_write) { esp->fresh = NULL; return false; }
        memcpy(esp->fresh_buf, data, len); esp->fresh_buf[len] = '\0'; esp->fresh = esp->fresh_buf;
        return true;
    }
    if (esp->fail_live_writes > 0) {
        esp->fail_live_writes--;
        esp->live = "partial";
        return false;
    }
    memcpy(esp->live_buf, data, len); esp->live_buf[len] = '\0'; esp->live = esp->live_buf;
    return true;
}

static bool fake_matches(void *ctx, garnet_config_file_t file, const uint8_t *data, size_t len) {
    fake_esp_t *esp = (fake_esp_t *)ctx;
    const char *s = (file == GARNET_CONFIG_NEW) ? esp->fresh : esp->live;
    return s != NULL && strlen(s) == len && memcmp(s, data, len) == 0;
}

static bool fake_remove(void *ctx, garnet_config_file_t file) {
    fake_esp_t *esp = (fake_esp_t *)ctx;
    if (file == GARNET_CONFIG_NEW) { esp->fresh = NULL; return true; }
    if (esp->fail_remove) return false;
    if (esp->fresh == NULL) esp->lost_live = true;
    if (!esp->keep_on_remove) esp->live = NULL;
    return true;
}

static bool fake_rename(void *ctx) {
    fake_esp_t *esp = (fake_esp_t *)ctx;
    if (esp->fail_rename || esp->live != NULL) return false; /* SetInfo refuses an existing target */
    strcpy(esp->live_buf, esp->fresh); esp->live = esp->live_buf; esp->fresh = NULL;
    return true;
}

static void test_replace_config(void) {
    static const garnet_config_ops_t ops = { fake_write, fake_matches, fake_remove, fake_rename };
    const uint8_t *next = (const uint8_t *)"next";
    const uint8_t *old = (const uint8_t *)"old";
#define RUN(esp_) garnet_recover_replace_config(&ops, &(esp_), next, 4u, old, 3u)
#define LIVE_IS(esp_, s_) ((esp_).live != NULL && strcmp((esp_).live, (s_)) == 0)
    fake_esp_t ok = { .live = "old" };
    expect_true(RUN(ok) == GARNET_REPLACE_OK && LIVE_IS(ok, "next") && ok.fresh == NULL && !ok.lost_live,
                "replace: write, rename, and no leftover .new");
    fake_esp_t no_new = { .live = "old", .fail_new_write = true };
    expect_true(RUN(no_new) == GARNET_REPLACE_UNCHANGED && LIVE_IS(no_new, "old"),
                "replace: a failed .new write leaves config.plist alone");
    fake_esp_t no_remove = { .live = "old", .fail_remove = true };
    expect_true(RUN(no_remove) == GARNET_REPLACE_UNCHANGED && LIVE_IS(no_remove, "old") && no_remove.fresh == NULL,
                "replace: a config that cannot be deleted stays");
    fake_esp_t no_rename = { .live = "old", .fail_rename = true };
    expect_true(RUN(no_rename) == GARNET_REPLACE_OK && LIVE_IS(no_rename, "next"),
                "replace: a failed rename writes config.plist directly");
    fake_esp_t sticky = { .live = "old", .keep_on_remove = true };
    expect_true(RUN(sticky) == GARNET_REPLACE_OK && LIVE_IS(sticky, "next"),
                "replace: a delete that leaves the entry behind still ends with the new config");
    fake_esp_t one_bad = { .live = "old", .fail_rename = true, .fail_live_writes = 1 };
    expect_true(RUN(one_bad) == GARNET_REPLACE_ROLLED_BACK && LIVE_IS(one_bad, "old"),
                "replace: a failed direct write puts the previous config back");
    fake_esp_t dead = { .live = "old", .fail_rename = true, .fail_live_writes = 2 };
    expect_true(RUN(dead) == GARNET_REPLACE_NO_VALID_CONFIG && dead.fresh != NULL,
                "replace: when nothing can be written the .new copy is kept and reported");
#undef RUN
#undef LIVE_IS
}

int main(void) {
    test_empty_and_null_boot_args();
    test_strip_and_preserve_tokens();
    test_embedded_nul_and_duplicates();
    test_buffer_overflow_refused();
    test_exact_max_boundary();
    test_key_decoding();
    test_emergency_safe_mode_boot_args();
    test_plist_validation();
    test_small_bar_patch_replace_and_preserve();
    test_small_bar_patch_missing_key_insertions();
    test_small_bar_patch_fail_closed();
    test_sanitize_missing_kexts();
    test_replace_config();

    if (g_failures != 0) {
        fprintf(stderr, "recover_pure_test: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("PASS recover_pure_test (all cases)\n");
    return 0;
}
