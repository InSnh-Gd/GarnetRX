/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m3_shader_prewarm.cpp - Host unit tests for the read-only system
 * GRBA v4 PSO prewarm cache tier and the shader prewarm corpus/budget planner.
 */
#include "native/gm_native_binary_archive_pure.h"
#include "native/gm_native_cache.h"
#include "garnet_shader_prewarm_plan.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <set>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace gm::native;

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool cond, const char *msg) {
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::fprintf(stderr, "[FAIL] %s\n", msg);
    }
}

std::string make_temp_dir(const char *tag) {
    char tmpl[256];
    const char *base = std::getenv("TMPDIR");
    if (!base || !base[0]) base = "/tmp";
    std::snprintf(tmpl, sizeof(tmpl), "%s/gm-%s-XXXXXX", base, tag);
    char *res = ::mkdtemp(tmpl);
    return res ? std::string(res) : std::string();
}

void remove_tree(const std::string &path) {
    struct stat st{};
    if (::lstat(path.c_str(), &st) != 0) return;
    if (S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode)) {
        DIR *d = ::opendir(path.c_str());
        if (d) {
            while (struct dirent *de = ::readdir(d)) {
                if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
                    continue;
                remove_tree(path + "/" + de->d_name);
            }
            ::closedir(d);
        }
        ::rmdir(path.c_str());
    } else {
        ::unlink(path.c_str());
    }
}

bool write_raw_file(const std::string &path, const void *data, size_t len) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    const auto *p = static_cast<const uint8_t *>(data);
    size_t off = 0;
    while (off < len) {
        const ssize_t n = ::write(fd, p + off, len - off);
        if (n <= 0) {
            ::close(fd);
            return false;
        }
        off += static_cast<size_t>(n);
    }
    return ::close(fd) == 0;
}

PrewarmCacheIdentity make_identity(uint32_t family,
                                   uint32_t chip_rev,
                                   uint32_t gfx_level,
                                   uint32_t abi_ver,
                                   uint8_t digest_seed) {
    PrewarmCacheIdentity id{};
    id.family = family;
    id.chip_rev = chip_rev;
    id.gfx_level = gfx_level;
    id.garnet_abi_version = abi_ver;
    id.compiler_info_digest = Sha256::hash_bytes(&digest_seed, 1u);
    return id;
}

IsaCacheEntry make_entry(const Sha256Digest &key,
                         uint32_t gfx_level,
                         uint32_t abi_ver,
                         uint32_t marker) {
    ba::ArchiveComputePayload payload{};
    payload.shader_config.num_sgprs = 32u + (marker & 0xFu);
    payload.shader_config.num_vgprs = 16u;
    payload.shader_config.wave_size = 64u;
    payload.wave_size = 64u;
    payload.num_user_sgprs = 4u;
    payload.local_size[0] = 64u;
    payload.local_size[1] = 1u;
    payload.local_size[2] = 1u;
    payload.code_dwords = {0xBF810000u ^ marker, 0xBE800000u};
    payload.exec_size_bytes = static_cast<uint32_t>(payload.code_dwords.size() * 4u);
    payload.entry_name = "prewarm_kernel";

    IsaCacheEntry entry{};
    entry.key = key;
    entry.gfx_level = gfx_level;
    entry.garnet_abi_version = abi_ver;
    entry.shader_config = payload.shader_config;
    ba::encode_compute_payload(payload, entry.reflection_bytes);
    return entry;
}

void test_policy_and_path_resolution() {
    check(pso_prewarm_cache_enabled("0"), "GARNET_SKIP_SHADER_PREWARM=0 keeps prewarm enabled");
    check(pso_prewarm_cache_enabled(""), "empty skip env keeps prewarm enabled");
    check(!pso_prewarm_cache_enabled("1"), "GARNET_SKIP_SHADER_PREWARM=1 disables prewarm");
    check(pso_prewarm_cache_enabled("true"), "only exact 1 disables prewarm");

    check(!pso_prewarm_write_enabled("0"), "write mode disabled on 0");
    check(!pso_prewarm_write_enabled(""), "write mode disabled on empty");
    check(pso_prewarm_write_enabled("1"), "write mode enabled on exact 1");

    check(resolve_pso_prewarm_dir("/custom/prewarm///", kDefaultPsoPrewarmDir) == "/custom/prewarm",
          "absolute override strips trailing slashes");
    check(resolve_pso_prewarm_dir("", kDefaultPsoPrewarmDir) == std::string(kDefaultPsoPrewarmDir),
          "empty override falls back to default path");
    check(resolve_pso_prewarm_dir("relative/path", kDefaultPsoPrewarmDir).empty(),
          "relative override fails closed");
    check(resolve_pso_prewarm_dir("", "relative/default").empty(),
          "relative default fails closed");
}

void test_v4_codec_and_cross_gpu_rejection() {
    const PrewarmCacheIdentity navi44 = make_identity(100u, 0u, 12u, 7u, 0x11u);
    const PrewarmCacheIdentity navi48 = make_identity(101u, 0u, 12u, 7u, 0x22u);
    const PrewarmCacheIdentity navi44_rev2 = make_identity(100u, 2u, 12u, 7u, 0x11u);
    const PrewarmCacheIdentity navi44_abi8 = make_identity(100u, 0u, 12u, 8u, 0x11u);
    const PrewarmCacheIdentity navi44_comp = make_identity(100u, 0u, 12u, 7u, 0x99u);

    const Sha256Digest key = Sha256::hash_bytes("kernel-v4-test", 14u);
    const IsaCacheEntry entry = make_entry(key, 12u, 7u, 0x42u);

    std::vector<uint8_t> blob;
    check(serialize_grba_v4(entry, navi44, blob) == CacheStatus::Ok,
          "serialize_grba_v4 succeeds for valid entry");

    IsaCacheEntry decoded{};
    PrewarmCacheIdentity decoded_id{};
    check(deserialize_grba_v4(blob.data(), blob.size(), &key, &navi44, decoded, &decoded_id) ==
              CacheStatus::Ok,
          "deserialize_grba_v4 succeeds for matching key and GPU identity");
    check(decoded_id == navi44, "decoded identity matches Navi 44");
    check(decoded.reflection_bytes == entry.reflection_bytes, "decoded payload matches");

    check(deserialize_grba_v4(blob.data(), blob.size(), &key, &navi48, decoded) ==
              CacheStatus::KeyMismatch,
          "Navi 44 entry rejected on Navi 48");
    check(deserialize_grba_v4(blob.data(), blob.size(), &key, &navi44_rev2, decoded) ==
              CacheStatus::KeyMismatch,
          "chip_rev mismatch rejected");
    check(deserialize_grba_v4(blob.data(), blob.size(), &key, &navi44_abi8, decoded) ==
              CacheStatus::KeyMismatch,
          "garnet_abi_version mismatch rejected");
    check(deserialize_grba_v4(blob.data(), blob.size(), &key, &navi44_comp, decoded) ==
              CacheStatus::KeyMismatch,
          "compiler_info_digest mismatch rejected");

    const Sha256Digest wrong_key = Sha256::hash_bytes("other-kernel", 12u);
    check(deserialize_grba_v4(blob.data(), blob.size(), &wrong_key, &navi44, decoded) ==
              CacheStatus::KeyMismatch,
          "key mismatch rejected");

    /* Corrupt payload byte -> CorruptDigest */
    std::vector<uint8_t> flipped = blob;
    flipped.back() ^= 0x01u;
    check(deserialize_grba_v4(flipped.data(), flipped.size(), &key, &navi44, decoded) ==
              CacheStatus::CorruptDigest,
          "corrupt payload byte fails closed with CorruptDigest");

    /* Truncated archive -> CorruptFormat */
    check(deserialize_grba_v4(blob.data(), blob.size() - 8u, &key, &navi44, decoded) ==
              CacheStatus::CorruptFormat,
          "truncated GRBA v4 fails closed with CorruptFormat");

    /* Bad magic -> CorruptFormat */
    std::vector<uint8_t> bad_magic = blob;
    bad_magic[0] = 'X';
    check(deserialize_grba_v4(bad_magic.data(), bad_magic.size(), &key, &navi44, decoded) ==
              CacheStatus::CorruptFormat,
          "bad magic fails closed with CorruptFormat");

    /* Non-zero reserved byte -> CorruptFormat */
    std::vector<uint8_t> bad_res = blob;
    bad_res[120] = 0xFFu;
    check(deserialize_grba_v4(bad_res.data(), bad_res.size(), &key, &navi44, decoded) ==
              CacheStatus::CorruptFormat,
          "non-zero reserved bytes fail closed with CorruptFormat");

    /* Legacy v3 buffer rejected by v4 reader */
    std::vector<uint8_t> v3_blob;
    check(serialize_grba_v3(entry, v3_blob) == CacheStatus::Ok, "serialize_grba_v3 succeeds");
    check(deserialize_grba_v4(v3_blob.data(), v3_blob.size(), &key, &navi44, decoded) ==
              CacheStatus::LegacyVersionMiss,
          "GRBA v3 archive rejected by v4 reader as LegacyVersionMiss");
}

void test_readonly_prewarm_tier_and_user_precedence() {
    const std::string tmp = make_temp_dir("prewarm-tier");
    check(!tmp.empty(), "created temp dir");
    if (tmp.empty()) return;

    const std::string user_root = tmp + "/user-cache";
    const std::string prewarm_root = tmp + "/system-prewarm";
    const PrewarmCacheIdentity navi44 = make_identity(100u, 0u, 12u, 7u, 0x33u);
    const PrewarmCacheIdentity navi48 = make_identity(101u, 0u, 12u, 7u, 0x44u);
    const std::string build_id = "build=test-uuid-040";

    const Sha256Digest k_only_prewarm = Sha256::hash_bytes("only-prewarm", 12u);
    const Sha256Digest k_both = Sha256::hash_bytes("both-tiers", 10u);
    const Sha256Digest k_missing = Sha256::hash_bytes("never-stored", 12u);
    const Sha256Digest k_corrupt = Sha256::hash_bytes("corrupt-entry", 13u);

    const IsaCacheEntry e_prewarm_only = make_entry(k_only_prewarm, 12u, 7u, 0x101u);
    const IsaCacheEntry e_prewarm_both = make_entry(k_both, 12u, 7u, 0x202u);
    const IsaCacheEntry e_user_both = make_entry(k_both, 12u, 7u, 0x999u);

    std::string err;
    PrewarmPsoDiskCache writer;
    check(writer.init_writable(prewarm_root, navi44, build_id, err), "prewarm writer init");
    check(writer.put(e_prewarm_only, &err) == CacheStatus::Ok, "prewarm writer put only_prewarm");
    check(writer.put(e_prewarm_both, &err) == CacheStatus::Ok, "prewarm writer put both");

    /* Plant a corrupt file in the prewarm partition */
    const std::string corrupt_path = writer.entry_path(k_corrupt);
    const uint8_t junk[32] = {'G', 'R', 'B', 'A', 4, 0, 0, 0};
    check(write_raw_file(corrupt_path, junk, sizeof(junk)), "planted corrupt prewarm file");

    /* Open read-only prewarm cache for Navi 44 */
    PrewarmPsoDiskCache ro_navi44;
    check(ro_navi44.init_readonly(prewarm_root, navi44, build_id, err), "ro prewarm init Navi 44");
    check(!ro_navi44.is_writable(), "ro prewarm is not writable");
    check(ro_navi44.put(e_prewarm_only, &err) == CacheStatus::InvalidArg,
          "ro prewarm refuses writes fail-closed");

    /* Cross-GPU Navi 48 reader cannot open Navi 44 partition */
    PrewarmPsoDiskCache ro_navi48;
    check(!ro_navi48.init_readonly(prewarm_root, navi48, build_id, err),
          "Navi 48 ro prewarm fails to open absent Navi 48 partition");

    /* Even if someone copies a Navi 44 .grba file into a Navi 48 partition, get() fails closed */
    PrewarmPsoDiskCache writer_n48;
    check(writer_n48.init_writable(prewarm_root, navi48, build_id, err), "writer Navi 48 init");
    std::vector<uint8_t> n44_raw;
    check(serialize_grba_v4(e_prewarm_only, navi44, n44_raw) == CacheStatus::Ok, "ser n44");
    check(write_raw_file(writer_n48.entry_path(k_only_prewarm), n44_raw.data(), n44_raw.size()),
          "copied n44 blob into n48 partition");
    PrewarmPsoDiskCache ro_n48_check;
    check(ro_n48_check.init_readonly(prewarm_root, navi48, build_id, err), "ro n48 init");
    IsaCacheEntry cross_out{};
    check(ro_n48_check.get(k_only_prewarm, cross_out) == CacheStatus::KeyMismatch,
          "cross-GPU Navi 44 file inside Navi 48 partition rejected fail-closed");

    /* Wire read-only prewarm tier as fallback on user cache */
    NativeIsaDiskCache user_cache;
    check(user_cache.init(user_root, "org.test.app", "id-1", err), "user cache init");
    user_cache.attach_readonly_prewarm(&ro_navi44);
    check(user_cache.put(e_user_both, &err) == CacheStatus::Ok, "user cache put k_both");

    /* Ensure env is unset for fallback hit test */
    ::unsetenv("GARNET_SKIP_SHADER_PREWARM");

    /* 1. Fallback hit when user cache misses */
    IsaCacheEntry out{};
    check(user_cache.get(k_only_prewarm, out) == CacheStatus::Ok,
          "fallback hits read-only prewarm tier on user cache miss");
    check(out.reflection_bytes == e_prewarm_only.reflection_bytes,
          "fallback returns prewarm payload");

    /* 2. User cache always wins on hit */
    out = {};
    check(user_cache.get(k_both, out) == CacheStatus::Ok, "user cache hit succeeds");
    check(out.reflection_bytes == e_user_both.reflection_bytes,
          "user cache entry takes precedence over prewarm entry");

    /* 3. Miss on both tiers returns Miss */
    check(user_cache.get(k_missing, out) == CacheStatus::Miss, "missing key returns Miss");

    /* 4. Corrupt prewarm entry fails closed (does not return Ok; does not delete file) */
    check(ro_navi44.get(k_corrupt, out) == CacheStatus::CorruptFormat,
          "corrupt prewarm file rejected as CorruptFormat");
    check(user_cache.get(k_corrupt, out) == CacheStatus::Miss,
          "user cache fallback fails closed on corrupt prewarm file");
    struct stat cst{};
    check(::lstat(corrupt_path.c_str(), &cst) == 0,
          "read-only prewarm never unlinks files");

    /* 5. GARNET_SKIP_SHADER_PREWARM=1 disables fallback */
    ::setenv("GARNET_SKIP_SHADER_PREWARM", "1", 1);
    check(user_cache.get(k_only_prewarm, out) == CacheStatus::Miss,
          "GARNET_SKIP_SHADER_PREWARM=1 disables prewarm fallback");
    check(user_cache.get(k_both, out) == CacheStatus::Ok,
          "user cache still hits when GARNET_SKIP_SHADER_PREWARM=1");
    ::unsetenv("GARNET_SKIP_SHADER_PREWARM");

    /* 6. Symlink entry in prewarm directory is refused */
    const Sha256Digest k_sym = Sha256::hash_bytes("sym-entry", 9u);
    const std::string sym_path = writer.entry_path(k_sym);
    check(::symlink(writer.entry_path(k_only_prewarm).c_str(), sym_path.c_str()) == 0,
          "created symlink in prewarm dir");
    check(ro_navi44.get(k_sym, out) == CacheStatus::SymlinkRefused,
          "symlink entry in prewarm dir refused with SymlinkRefused");

    /* 7. Build identity ignores runtime/cache-control and prewarm-only env vars. */
    const char *const kIgnoredEnvVars[] = {
        "GARNET_ALLOW",
        "GARNET_NATIVE_DISK_CACHE",
        "GARNET_NATIVE_DISK_CACHE_DIR",
        "GARNET_PSO_PREWARM_WRITE",
        "GARNET_PSO_PREWARM_DIR",
        "GARNET_SKIP_SHADER_PREWARM",
        "GARNET_SHADER_PREWARM_BIN",
    };
    for (const char *var : kIgnoredEnvVars) {
        ::unsetenv(var);
    }
    const std::string id_base = native_disk_cache_build_identity();
    PrewarmPsoDiskCache part_base;
    check(part_base.init_writable(tmp + "/part-base", navi44, id_base, err),
          "init prewarm cache with base build identity");

    ::setenv("GARNET_ALLOW", "1", 1);
    ::setenv("GARNET_NATIVE_DISK_CACHE", "0", 1);
    ::setenv("GARNET_NATIVE_DISK_CACHE_DIR", "/tmp/alt-cache", 1);
    ::setenv("GARNET_PSO_PREWARM_WRITE", "1", 1);
    ::setenv("GARNET_PSO_PREWARM_DIR", "/tmp/some-dir", 1);
    ::setenv("GARNET_SKIP_SHADER_PREWARM", "1", 1);
    ::setenv("GARNET_SHADER_PREWARM_BIN", "/tmp/garnet-shader-prewarm", 1);
    const std::string id_with_prewarm_env = native_disk_cache_build_identity();
    PrewarmPsoDiskCache part_env;
    check(part_env.init_writable(tmp + "/part-base", navi44, id_with_prewarm_env, err),
          "init prewarm cache with runtime/prewarm env vars");
    for (const char *var : kIgnoredEnvVars) {
        ::unsetenv(var);
    }
    check(id_base == id_with_prewarm_env,
          "native_disk_cache_build_identity ignores GARNET_ALLOW, GARNET_NATIVE_DISK_CACHE*, and prewarm env vars");
    check(part_base.partition_dir() == part_env.partition_dir(),
          "prewarm partition dir is identical with/without GARNET_ALLOW=1 and GARNET_NATIVE_DISK_CACHE=0");

    /* Verify an entry written with runtime/prewarm env vars is hit by a clean reader. */
    const Sha256Digest k_env_match = Sha256::hash_bytes("env-match", 9u);
    const IsaCacheEntry e_env_match = make_entry(k_env_match, 12u, 7u, 0x303u);
    check(part_env.put(e_env_match, &err) == CacheStatus::Ok, "put entry under runtime/prewarm env");
    PrewarmPsoDiskCache ro_clean;
    check(ro_clean.init_readonly(tmp + "/part-base", navi44, id_base, err),
          "clean ro prewarm reader opens partition written with GARNET_ALLOW=1");
    IsaCacheEntry matched_out{};
    check(ro_clean.get(k_env_match, matched_out) == CacheStatus::Ok,
          "clean ro prewarm reader hits entry written with GARNET_ALLOW=1 and GARNET_NATIVE_DISK_CACHE=0");

    /* 8. PrewarmPsoDiskCache enforces 0755 dirs and 0644 files even under umask(0077). */
    const std::string umask_root = tmp + "/umask077-prewarm";
    const mode_t saved_umask = ::umask(0077);
    PrewarmPsoDiskCache umask_writer;
    const bool umask_init_ok = umask_writer.init_writable(umask_root, navi44, id_base, err);
    const Sha256Digest k_umask = Sha256::hash_bytes("umask077-entry", 14u);
    const IsaCacheEntry e_umask = make_entry(k_umask, 12u, 7u, 0x404u);
    const CacheStatus umask_put_st =
        umask_init_ok ? umask_writer.put(e_umask, &err) : CacheStatus::InvalidArg;
    ::umask(saved_umask);
    check(umask_init_ok, "prewarm writer init succeeds under umask(0077)");
    check(umask_put_st == CacheStatus::Ok, "prewarm writer put succeeds under umask(0077)");

    struct stat v4_st{}, part_st{}, file_st{};
    check(::lstat((umask_root + "/grba-v4").c_str(), &v4_st) == 0 &&
              (v4_st.st_mode & 0777) == 0755,
          "grba-v4 directory has mode 0755 under umask(0077)");
    check(::lstat(umask_writer.partition_dir().c_str(), &part_st) == 0 &&
              (part_st.st_mode & 0777) == 0755,
          "grba-v4 partition directory has mode 0755 under umask(0077)");
    check(::lstat(umask_writer.entry_path(k_umask).c_str(), &file_st) == 0 &&
              (file_st.st_mode & 0777) == 0644,
          "grba-v4 .grba entry file has mode 0644 under umask(0077)");

    remove_tree(tmp);
}

void test_prewarm_planner_and_watchdog() {
    size_t count = 0u;
    const GarnetPrewarmItem *corpus = garnet_prewarm_corpus(&count);
    check(corpus != nullptr && count >= 18u, "prewarm corpus has >= 18 high-value shaders");

    std::set<std::string> ids;
    size_t n_meta = 0u, n_ui = 0u, n_compute = 0u;
    bool all_valid = true;
    for (size_t i = 0u; i < count; ++i) {
        const auto &it = corpus[i];
        if (!it.id || !it.id[0] || !it.msl_source || !it.msl_source[0]) {
            all_valid = false;
        }
        if (it.id) ids.insert(it.id);
        if (it.category == GARNET_PREWARM_CAT_INTERNAL_META) ++n_meta;
        if (it.category == GARNET_PREWARM_CAT_UI_2D) ++n_ui;
        if (it.category == GARNET_PREWARM_CAT_COMPUTE_PRIMITIVES) ++n_compute;
        if (it.kind == GARNET_PREWARM_KIND_COMPUTE) {
            if (!it.compute_fn || !it.compute_fn[0]) all_valid = false;
        } else {
            if (!it.vertex_fn || !it.fragment_fn || it.pixel_format == GARNET_PREWARM_PF_NONE)
                all_valid = false;
        }
    }
    check(all_valid, "all corpus items have valid entry points, formats, and MSL source");
    check(ids.size() == count, "all corpus item IDs are unique");
    check(n_meta >= 6u && n_ui >= 6u && n_compute >= 6u,
          "corpus covers meta/FSR3/BVH8, 2D/UI/HDR10, and compute primitives");

    /* Category parsing and selection */
    uint32_t mask = 0u;
    check(garnet_prewarm_parse_category("all", &mask) && mask == GARNET_PREWARM_CAT_ALL,
          "parse category all");
    check(garnet_prewarm_parse_category("meta", &mask) && mask == GARNET_PREWARM_CAT_INTERNAL_META,
          "parse category meta");
    check(garnet_prewarm_parse_category("ui", &mask) && mask == GARNET_PREWARM_CAT_UI_2D,
          "parse category ui");
    check(garnet_prewarm_parse_category("compute", &mask) &&
              mask == GARNET_PREWARM_CAT_COMPUTE_PRIMITIVES,
          "parse category compute");
    check(!garnet_prewarm_parse_category("invalid", &mask), "reject invalid category");

    GarnetPrewarmBudget b{};
    garnet_prewarm_default_budget(&b);
    b.category_mask = GARNET_PREWARM_CAT_UI_2D;
    std::vector<size_t> sel(count);
    check(garnet_prewarm_select_indices(&b, sel.data(), sel.size()) == n_ui,
          "category filter selects UI items only");

    b.category_mask = GARNET_PREWARM_CAT_ALL;
    b.max_pipelines = 5u;
    check(garnet_prewarm_select_indices(&b, sel.data(), sel.size()) == 5u,
          "max_pipelines caps selected count");

    /* Budget clamping */
    GarnetPrewarmBudget raw{10ull, 1024ull, 0u, 0u};
    GarnetPrewarmBudget clamped{};
    garnet_prewarm_clamp_budget(&raw, &clamped);
    check(clamped.max_wall_time_ms == kGarnetPrewarmMinWallTimeMs, "wall time clamped to min");
    check(clamped.max_memory_bytes == kGarnetPrewarmMinMemoryBytes, "memory clamped to min");
    check(clamped.category_mask == GARNET_PREWARM_CAT_ALL, "zero mask defaults to ALL");

    /* Watchdog stop checks */
    GarnetPrewarmBudget wb{};
    garnet_prewarm_default_budget(&wb);
    check(garnet_prewarm_watchdog_should_stop(1000ull, 100ull * 1024ull * 1024ull, &wb) ==
              GARNET_PREWARM_STOP_NONE,
          "watchdog continues under limits");
    check(garnet_prewarm_watchdog_should_stop(wb.max_wall_time_ms, 100ull * 1024ull * 1024ull, &wb) ==
              GARNET_PREWARM_STOP_WALL_TIME,
          "watchdog stops on wall-time limit");
    check(garnet_prewarm_watchdog_should_stop(1000ull, wb.max_memory_bytes, &wb) ==
              GARNET_PREWARM_STOP_MEMORY,
          "watchdog stops on memory limit");

    /* Skip / deferral decision matrix */
    check(garnet_prewarm_decide("1", true, true) == GARNET_PREWARM_DECISION_SKIP_ENV,
          "GARNET_SKIP_SHADER_PREWARM=1 skips even when driver active");
    check(garnet_prewarm_decide("0", false, false) == GARNET_PREWARM_DECISION_DEFER_NO_DRIVER,
          "inactive driver defers cleanly");
    check(garnet_prewarm_decide(nullptr, true, false) == GARNET_PREWARM_DECISION_DEFER_NO_METAL,
          "unavailable Metal device defers cleanly");
    check(garnet_prewarm_decide(nullptr, true, true) == GARNET_PREWARM_DECISION_RUN,
          "active driver + Metal device runs prewarm");
}

} // namespace

int main() {
    test_policy_and_path_resolution();
    test_v4_codec_and_cross_gpu_rejection();
    test_readonly_prewarm_tier_and_user_precedence();
    test_prewarm_planner_and_watchdog();
    std::printf("test_native_m3_shader_prewarm: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
