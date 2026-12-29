#define _POSIX_C_SOURCE 200809L
#include "garnet_cl_compiler.h"
#include "garnet_cl_probe_pure.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int find_candidate(char candidates[][GARNET_CL_PROBE_PATH_MAX], size_t count, const char *target) {
    for (size_t i = 0u; i < count; ++i) {
        if (strcmp(candidates[i], target) == 0) return (int)i;
    }
    return -1;
}

static void test_icd_candidate_priority(void) {
    /* Create a temporary Vulkan ICD JSON manifest to test VK_ICD_FILENAMES extraction. */
    char json_path[] = "/tmp/garnet_cl_icd_XXXXXX";
    const int fd = mkstemp(json_path);
    assert(fd >= 0);
    const char *manifest =
        "{\n"
        "  \"file_format_version\": \"1.0.0\",\n"
        "  \"ICD\": {\n"
        "    \"library_path\": \"./custom/libvulkan_radeon.dylib\",\n"
        "    \"api_version\": \"1.4.0\"\n"
        "  }\n"
        "}\n";
    assert(write(fd, manifest, strlen(manifest)) == (ssize_t)strlen(manifest));
    close(fd);

    char out[GARNET_CL_PROBE_MAX_CANDIDATES][GARNET_CL_PROBE_PATH_MAX];

    /* 1. Explicit GARNET_OPENCL_VK_ICD takes sole fail-closed priority. */
    size_t n = garnet_cl_vk_collect_icd_candidates(
        true, "/override/icd.dylib", "/garnet/icd.dylib", json_path, "/dyld/dir",
        out, GARNET_CL_PROBE_MAX_CANDIDATES);
    assert(n == 1u);
    assert(strcmp(out[0], "/override/icd.dylib") == 0);

    /* 2. macOS search order: GARNET_VK_ICD, VK_ICD_FILENAMES, DYLD_LIBRARY_PATH,
     *    standalone /Library/Application Support/Garnet/vulkan, legacy GarnetMetal.bundle fallback,
     *    legacy Application Support root, bare dylib, THEN /usr/local fallback. */
    n = garnet_cl_vk_collect_icd_candidates(
        true, NULL, "/env/garnet_vk.dylib", json_path, "/opt/custom/lib:/second/lib",
        out, GARNET_CL_PROBE_MAX_CANDIDATES);
    const int idx_garnet_env = find_candidate(out, n, "/env/garnet_vk.dylib");
    const int idx_vk_icd     = find_candidate(out, n, "/tmp/custom/libvulkan_radeon.dylib");
    const int idx_dyld0      = find_candidate(out, n, "/opt/custom/lib/libvulkan_radeon.dylib");
    const int idx_dyld1      = find_candidate(out, n, "/second/lib/libvulkan_radeon.dylib");
    const int idx_standalone = find_candidate(out, n, "/Library/Application Support/Garnet/vulkan/libvulkan_radeon.dylib");
    const int idx_bundle     = find_candidate(out, n, "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libvulkan_radeon.dylib");
    const int idx_support    = find_candidate(out, n, "/Library/Application Support/Garnet/libvulkan_radeon.dylib");
    const int idx_usr_local  = find_candidate(out, n, "/usr/local/lib/libvulkan_radeon.dylib");

    assert(idx_garnet_env == 0);
    assert(idx_vk_icd > idx_garnet_env);
    assert(idx_dyld0 > idx_vk_icd);
    assert(idx_dyld1 > idx_dyld0);
    assert(idx_standalone > idx_dyld1);
    assert(idx_bundle > idx_standalone);
    assert(idx_support > idx_bundle);
    assert(idx_usr_local > idx_bundle);
    assert(idx_usr_local > idx_support);

    /* 3. Linux search order keeps native .so defaults and honors VK_ICD_FILENAMES. */
    n = garnet_cl_vk_collect_icd_candidates(
        false, NULL, NULL, "/opt/mesa/libvulkan_radeon.so", NULL,
        out, GARNET_CL_PROBE_MAX_CANDIDATES);
    assert(find_candidate(out, n, "/opt/mesa/libvulkan_radeon.so") == 0);
    assert(find_candidate(out, n, "libvulkan_radeon.so") > 0);
    assert(find_candidate(out, n, "libvulkan.so.1") > 0);

    unlink(json_path);
    printf("[PASS] test_icd_candidate_priority\n");
}

static void test_clspv_candidate_priority(void) {
    char out[GARNET_CL_PROBE_MAX_CANDIDATES][GARNET_CL_PROBE_PATH_MAX];

    /* 1. Explicit overrides (test builds only) take sole fail-closed priority. */
    size_t n = garnet_cl_collect_clspv_candidates(
        NULL, "/custom/bin/clspv", "/usr/bin:/opt/tools/bin",
        out, GARNET_CL_PROBE_MAX_CANDIDATES);
    assert(n == 1u);
    assert(strcmp(out[0], "/custom/bin/clspv") == 0);

    /* 2. A release build passes no environment: the installed compiler is the only candidate. */
    n = garnet_cl_collect_clspv_candidates(NULL, NULL, NULL, out, GARNET_CL_PROBE_MAX_CANDIDATES);
    assert(n == 1u);
    assert(strcmp(out[0], "/Library/Application Support/Garnet/bin/clspv") == 0);

    /* 3. PATH (test builds only) comes after the installed compiler and adds nothing else. */
    n = garnet_cl_collect_clspv_candidates(
        NULL, NULL, "/nix/profile/bin:/custom/tools",
        out, GARNET_CL_PROBE_MAX_CANDIDATES);
    assert(n == 3u);
    assert(strcmp(out[0], "/Library/Application Support/Garnet/bin/clspv") == 0);
    assert(strcmp(out[1], "/nix/profile/bin/clspv") == 0);
    assert(strcmp(out[2], "/custom/tools/clspv") == 0);

    printf("[PASS] test_clspv_candidate_priority\n");
}

/* This binary builds the compiler hook without the test define, as a release build does. */
static void test_clspv_release_ignores_environment(void) {
    assert(setenv("GARNET_OPENCL_CLSPV", "/bin/sh", 1) == 0);
    assert(setenv("GARNET_CLSPV", "/bin/sh", 1) == 0);
    assert(setenv("PATH", "/bin:/usr/bin", 1) == 0);
    char path[GARNET_CL_PROBE_PATH_MAX] = "";
    if (garnet_cl_compiler_available(path, sizeof(path))) {
        assert(strcmp(path, "/Library/Application Support/Garnet/bin/clspv") == 0);
    }
    unsetenv("GARNET_OPENCL_CLSPV");
    unsetenv("GARNET_CLSPV");
    printf("[PASS] test_clspv_release_ignores_environment\n");
}

static void put(char *out, size_t cap, const char *root, const char *rel) {
    assert(snprintf(out, cap, "%s%s", root, rel) < (int)cap);
}

static void test_clspv_trust_checks(void) {
    char root[] = "/tmp/garnet_clspv_trust_XXXXXX";
    assert(mkdtemp(root) != NULL);
    char app[256], bin[256], exe[256], real[256];
    put(app, sizeof(app), root, "/app");
    put(bin, sizeof(bin), root, "/app/bin");
    put(exe, sizeof(exe), root, "/app/bin/clspv");
    put(real, sizeof(real), root, "/app/real");
    assert(mkdir(app, 0755) == 0 && mkdir(bin, 0755) == 0);
    FILE *fp = fopen(exe, "w");
    assert(fp != NULL && fclose(fp) == 0);
    assert(chmod(app, 0755) == 0 && chmod(bin, 0755) == 0 && chmod(exe, 0755) == 0);

    const uid_t me = getuid();
    const char *rel = "/app/bin/clspv";
    assert(garnet_cl_probe_trusted_exec(root, rel, me));
    assert(!garnet_cl_probe_trusted_exec(root, rel, me + 1u)); /* not owned by the required user */
    assert(!garnet_cl_probe_trusted_exec(root, "/app/bin/missing", me));
    assert(!garnet_cl_probe_trusted_exec(root, "/app/bin", me)); /* not a regular file */

    const char *const writable[] = { root, app, bin, exe };
    for (size_t i = 0u; i < sizeof(writable) / sizeof(writable[0]); ++i) {
        const mode_t modes[] = { 0775, 0757 };
        for (size_t m = 0u; m < 2u; ++m) {
            assert(chmod(writable[i], modes[m]) == 0);
            assert(!garnet_cl_probe_trusted_exec(root, rel, me));
        }
        assert(chmod(writable[i], 0755) == 0);
    }

    assert(chmod(exe, 0644) == 0);
    assert(!garnet_cl_probe_trusted_exec(root, rel, me)); /* not executable */
    assert(chmod(exe, 0755) == 0);

    /* a symlink as the file, then as a directory on the way */
    assert(rename(exe, real) == 0 && symlink(real, exe) == 0);
    assert(!garnet_cl_probe_trusted_exec(root, rel, me));
    assert(unlink(exe) == 0 && rename(real, exe) == 0);
    assert(rename(bin, real) == 0 && symlink(real, bin) == 0);
    assert(!garnet_cl_probe_trusted_exec(root, rel, me));
    assert(unlink(bin) == 0 && rename(real, bin) == 0);
    assert(garnet_cl_probe_trusted_exec(root, rel, me));

    assert(unlink(exe) == 0 && rmdir(bin) == 0 && rmdir(app) == 0 && rmdir(root) == 0);
    printf("[PASS] test_clspv_trust_checks\n");
}

static void test_max_clock_derivation(void) {
    /* 1. Linux sysfs pp_dpm_sclk parsing selects highest advertised MHz. */
    assert(garnet_cl_parse_dpm_sclk_mhz("0: 500Mhz \n1: 2100Mhz \n2: 3130Mhz *\n") == 3130u);
    assert(garnet_cl_parse_dpm_sclk_mhz("0: 800Mhz *\n1: 2450Mhz\n") == 2450u);
    assert(garnet_cl_parse_dpm_sclk_mhz("invalid text") == 0u);
    assert(garnet_cl_parse_dpm_sclk_mhz(NULL) == 0u);

    /* 2. Explicit env override takes precedence when valid, ignored when bogus. */
    assert(garnet_cl_derive_max_clock_mhz("2970", 2400u, 0.5f) == 2970u);
    assert(garnet_cl_derive_max_clock_mhz("0", 2400u, 0.5f) == 2400u);
    assert(garnet_cl_derive_max_clock_mhz("bad", 2400u, 0.5f) == 2400u);

    /* 3. Platform telemetry clock overrides timestampPeriod fallback. */
    assert(garnet_cl_derive_max_clock_mhz(NULL, 2850u, 10.0f) == 2850u);

    /* 4. Core-clock timestampPeriod (< 2.0 ns, > 500 MHz) derives real MHz. */
    assert(garnet_cl_derive_max_clock_mhz(NULL, 0u, 0.4f) == 2500u);
    assert(garnet_cl_derive_max_clock_mhz(NULL, 0u, 0.3125f) == 3200u);

    /* 5. Refclk timestampPeriod (>= 2.0 ns, e.g. 10 ns = 100 MHz crystal) falls back to non-zero 1000 MHz per OpenCL 3.0. */
    assert(garnet_cl_derive_max_clock_mhz(NULL, 0u, 10.0f) == GARNET_CL_FALLBACK_MAX_CLOCK_MHZ);
    assert(garnet_cl_derive_max_clock_mhz(NULL, 0u, 0.0f) == GARNET_CL_FALLBACK_MAX_CLOCK_MHZ);
    assert(GARNET_CL_FALLBACK_MAX_CLOCK_MHZ == 1000u);

    printf("[PASS] test_max_clock_derivation\n");
}

int main(void) {
    test_icd_candidate_priority();
    test_clspv_candidate_priority();
    test_clspv_release_ignores_environment();
    test_clspv_trust_checks();
    test_max_clock_derivation();
    printf("ALL OPENCL PROBE TESTS PASSED\n");
    return 0;
}
