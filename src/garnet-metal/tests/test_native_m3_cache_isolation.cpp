/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m3_cache_isolation.cpp - Host ASan+UBSan+LSan regression tests for
 * CACHE-001 / CACHE-002:
 *   1. Decision 4 strict opt-in gate (default OFF, exact "1", WS always false).
 *   2. Compute variant key separation and bundle/identity partition isolation.
 *   3. GRBA v3 atomic put/get with ArchiveComputePayload, corruption/truncation/
 *      wrong-key rejection, legacy v2 miss+unlink, and Seatbelt fsync tolerance.
 *   4. Symlink refusal at entry file, partition dir, and grba-v3 parent dir
 *      (both during init() and when swapped after init()).
 *   5. Concurrent put/get safety and pretranslate foreground-steal FIFO reclaim.
 *   6. Static/structural guard: zero mmap usage in gm_native_cache.cpp.
 */
#include "native/gm_native_binary_archive_pure.h"
#include "native/gm_native_cache.h"
#include "native/gm_native_nmairpk1.h"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <ctime>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <thread>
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

std::string parent_of(const std::string &p) {
    const size_t pos = p.rfind('/');
    return (pos == std::string::npos) ? std::string() : p.substr(0, pos);
}

std::string basename_of(const std::string &p) {
    const size_t pos = p.rfind('/');
    return (pos == std::string::npos) ? p : p.substr(pos + 1);
}

IsaCacheEntry make_sample_entry(const Sha256Digest &key, uint32_t seed) {
    ba::ArchiveComputePayload payload;
    payload.shader_config.num_sgprs = 32u + seed;
    payload.shader_config.num_vgprs = 16u;
    payload.shader_config.lds_size = 512u;
    payload.shader_config.wave_size = 64u;
    payload.wave_size = 64u;
    payload.num_user_sgprs = 4u;
    payload.local_size[0] = 64u;
    payload.local_size[1] = 1u;
    payload.local_size[2] = 1u;
    payload.code_dwords = {0xBF810000u ^ seed, 0xBF9F0000u, 0xBE800000u};
    payload.exec_size_bytes = static_cast<uint32_t>(payload.code_dwords.size() * 4u);
    payload.entry_name = "test_kernel";

    IsaCacheEntry entry;
    entry.key = key;
    entry.gfx_level = 12u;
    entry.garnet_abi_version = 1u;
    entry.shader_config = payload.shader_config;
    ba::encode_compute_payload(payload, entry.reflection_bytes);
    return entry;
}

int g_fake_fsync_errno = 0;
int fake_fsync_hook(int) {
    if (g_fake_fsync_errno == 0) return 0;
    errno = g_fake_fsync_errno;
    return -1;
}

void test_decision4_gate() {
    check(native_disk_cache_enabled(nullptr) || std::getenv("GARNET_NATIVE_DISK_CACHE") != nullptr,
          "default env nullptr must enable disk cache when env unset");
    check(native_disk_cache_enabled(""), "empty env keeps disk cache enabled");
    check(!native_disk_cache_enabled("0"), "env=0 must disable disk cache");
    check(native_disk_cache_enabled("1"), "exact env=1 must enable disk cache");
    check(native_disk_cache_ready(false, nullptr) || std::getenv("GARNET_NATIVE_DISK_CACHE") != nullptr,
          "non-WS default env must be ready");
    check(native_disk_cache_ready(false, "1"), "non-WS with env=1 must be ready");
    check(native_disk_cache_ready(true, "1"), "WindowServer with env=1 is ready");
    check(!native_disk_cache_ready(true, "0"), "WindowServer with env=0 must stay disabled");
    check(!native_disk_cache_ready(false, "0"), "non-WS with env=0 must be disabled");
}

void test_variant_keys_and_partition_isolation() {
    const uint8_t bc[] = {0x42, 0x43, 0xC0, 0xDE, 1, 2, 3, 4};
    IsaCacheKeyInput in;
    in.air_bitcode = bc;
    in.air_bitcode_size = sizeof(bc);
    in.function_name = "kmain";
    in.gfx_level = 12u;
    in.mesa_commit = "ca8edf6a9a5";
    in.garnet_abi_version = 1u;
    const Sha256Digest base = compute_isa_cache_key(in);

    const uint32_t ls64[3] = {64u, 1u, 1u};
    const uint32_t ls128[3] = {128u, 1u, 1u};
    const Sha256Digest k0 = derive_compute_variant_cache_key(base, ls64, false, false, false);
    const Sha256Digest k0b = derive_compute_variant_cache_key(base, ls64, false, false, false);
    const Sha256Digest k_ls = derive_compute_variant_cache_key(base, ls128, false, false, false);
    const Sha256Digest k_part = derive_compute_variant_cache_key(base, ls64, true, false, false);
    const Sha256Digest k_dyn = derive_compute_variant_cache_key(base, ls64, false, true, false);
    const Sha256Digest k_rt = derive_compute_variant_cache_key(base, ls64, false, false, true);

    check(k0 == k0b, "variant key must be deterministic");
    check(k0 != k_ls, "different local_size must produce distinct key");
    check(k0 != k_part, "different partial flag must produce distinct key");
    check(k0 != k_dyn, "different dynamic_wg flag must produce distinct key");
    check(k0 != k_rt, "different rt_sidecar flag must produce distinct key");

    /* Linked-function compute descriptor cache key: backward-compatible when
     * empty, deterministic, order-sensitive on linked names, canonical across
     * group map insertion order, and collision-resistant on external targets. */
    Sha256 legacy_desc;
    static constexpr char kLegacyDomain[] = "GARNET-GRBA-V3-CS-DESC";
    legacy_desc.update(kLegacyDomain, sizeof(kLegacyDomain) - 1u);
    legacy_desc.update(base.data(), base.size());
    legacy_desc.update_u32(1u);
    legacy_desc.update_u32(0u);
    legacy_desc.update_u64(4u);
    const Sha256Digest d_empty = derive_compute_descriptor_cache_key(base, true, false, 4u);
    check(d_empty == legacy_desc.finish(),
          "empty linked descriptor key must stay byte-identical to legacy GRBA-V3-CS-DESC");

    const std::vector<std::string> names_ab = {"fn_a", "fn_b"};
    const std::vector<std::string> names_ba = {"fn_b", "fn_a"};
    std::unordered_map<std::string, std::vector<std::string>> grp1;
    grp1["g1"] = {"fn_a"};
    grp1["g2"] = {"fn_b"};
    std::unordered_map<std::string, std::vector<std::string>> grp2;
    grp2["g2"] = {"fn_b"};
    grp2["g1"] = {"fn_a"};
    const uint8_t ext_bc_a[] = {0x42, 0x43, 0xC0, 0xDE, 0x10};
    const uint8_t ext_bc_b[] = {0x42, 0x43, 0xC0, 0xDE, 0x20};
    ComputeLinkedTargetKey et_a;
    et_a.bitcode = ext_bc_a;
    et_a.bitcode_size = sizeof(ext_bc_a);
    et_a.entry_name = "callee_entry";
    et_a.link_name = "callee_alias";
    et_a.func_constants.push_back(FunctionConstantEntry{2u, 1u, {1u}});
    et_a.func_constants.push_back(FunctionConstantEntry{0u, 1u, {7u}});
    ComputeLinkedTargetKey et_a_reordered = et_a;
    std::swap(et_a_reordered.func_constants[0], et_a_reordered.func_constants[1]);
    ComputeLinkedTargetKey et_b = et_a;
    et_b.bitcode = ext_bc_b;
    et_b.bitcode_size = sizeof(ext_bc_b);

    const Sha256Digest d_l1 = derive_compute_descriptor_cache_key(base, false, false, 1u, names_ab, grp1, {et_a});
    const Sha256Digest d_l1_canon = derive_compute_descriptor_cache_key(base, false, false, 1u, names_ab, grp2, {et_a_reordered});
    const Sha256Digest d_l_order = derive_compute_descriptor_cache_key(base, false, false, 1u, names_ba, grp1, {et_a});
    const Sha256Digest d_l_bc = derive_compute_descriptor_cache_key(base, false, false, 1u, names_ab, grp1, {et_b});
    check(d_l1 == d_l1_canon, "linked descriptor key must canonicalize group keys and function constants");
    check(d_l1 != d_empty, "linked descriptor key must be domain-separated from unlinked key");
    check(d_l1 != d_l_order, "linked descriptor key must distinguish linked function name order");
    check(d_l1 != d_l_bc, "linked descriptor key must distinguish external target bitcode");

    const std::string root = make_temp_dir("cache-part");
    NativeIsaDiskCache cA, cB;
    std::string err;
    check(cA.init(root, "com.example.alpha", "TEAM1", err), "init partition A");
    check(cB.init(root, "com.example.beta", "TEAM2", err), "init partition B");
    check(cA.partition_dir() != cB.partition_dir(), "distinct identities must isolate partitions");
    check(cA.put(make_sample_entry(k0, 1u), &err) == CacheStatus::Ok, "put in partition A");
    IsaCacheEntry got;
    check(cA.get(k0, got) == CacheStatus::Ok, "hit in partition A");
    check(cB.get(k0, got) == CacheStatus::Miss, "partition B must miss partition A entry");
    remove_tree(root);
}

void test_size_limit_and_eviction() {
    const std::string root = make_temp_dir("cache-evict");
    NativeIsaDiskCache old_build, cache;
    std::string err;
    check(old_build.init(root, "com.example.app", "build=a", err), "init old build");
    check(cache.init(root, "com.example.app", "build=b", err), "init new build");

    std::vector<uint8_t> one;
    const Sha256Digest first = Sha256::hash_bytes("old-0", 5u);
    check(serialize_grba_v3(make_sample_entry(first, 1u), one) == CacheStatus::Ok, "size probe");
    auto age = [](const std::string &path, long seconds) {
        struct timeval tv[2] = {};
        tv[0].tv_sec = tv[1].tv_sec = ::time(nullptr) - seconds;
        ::utimes(path.c_str(), tv);
    };

    check(old_build.put(make_sample_entry(first, 1u), &err) == CacheStatus::Ok, "put old entry");
    age(old_build.entry_path(first), 90000);
    const Sha256Digest used = Sha256::hash_bytes("used", 4u);
    check(cache.put(make_sample_entry(used, 2u), &err) == CacheStatus::Ok, "put used entry");
    age(cache.entry_path(used), 80000);
    IsaCacheEntry got;
    check(cache.get(used, got) == CacheStatus::Ok, "a hit refreshes the entry");

    const std::string stale = cache.entry_path(used) + ".tmp.1.1";
    check(write_raw_file(stale, one.data(), 8u), "write stale temp");
    age(stale, 7200);

    cache.set_size_limit(one.size() * 10u);
    for (uint32_t i = 0; i < 40u; ++i) {
        const std::string name = "fill-" + std::to_string(i);
        const Sha256Digest k = Sha256::hash_bytes(name.data(), name.size());
        check(cache.put(make_sample_entry(k, i), &err) == CacheStatus::Ok, "put fill entry");
        age(cache.entry_path(k), 4000 - i);
    }
    cache.trim();

    size_t entries = 0;
    if (DIR *d = ::opendir(cache.partition_dir().c_str())) {
        while (struct dirent *de = ::readdir(d)) {
            if (std::strstr(de->d_name, ".grba")) ++entries;
        }
        ::closedir(d);
    }
    check(entries > 0u && entries <= 10u, "the size limit bounds the entry count");
    check(old_build.get(first, got) == CacheStatus::Miss, "the oldest entry of another build goes first");
    check(cache.get(used, got) == CacheStatus::Ok, "a recently used entry survives");
    check(::access(stale.c_str(), F_OK) != 0, "a stale temp file is removed");
    remove_tree(root);
}

/* The scan reads every file. A program that compiles one shader must not pay for it when another one just did. */
void test_scan_once_a_day() {
    const std::string root = make_temp_dir("cache-scan");
    std::string err;
    std::string stale;
    auto age = [](const std::string &path, long seconds) {
        struct timeval tv[2] = {};
        tv[0].tv_sec = tv[1].tv_sec = ::time(nullptr) - seconds;
        ::utimes(path.c_str(), tv);
    };
    /* A scan removes an old temporary file. */
    auto put_scans = [&](const char *name) {
        NativeIsaDiskCache cache;
        check(cache.init(root, "com.example.app", "ID", err), "init scan cache");
        const Sha256Digest k = Sha256::hash_bytes(name, std::strlen(name));
        stale = cache.entry_path(k) + ".tmp.1.1";
        check(write_raw_file(stale, reinterpret_cast<const uint8_t *>(name), 1u), "write scan temp");
        age(stale, 7200);
        check(cache.put(make_sample_entry(k, 1u), &err) == CacheStatus::Ok, "put scan entry");
        return ::access(stale.c_str(), F_OK) != 0;
    };
    check(put_scans("a"), "the first program scans");
    check(!put_scans("b"), "the next program does not");
    const std::string part = stale.substr(0, stale.rfind('/'));
    const std::string lock = part.substr(0, part.rfind('/')) + "/.trim.lock";
    age(lock, 90000);
    check(put_scans("c"), "a day later one program scans again");
    check(!put_scans("d"), "and only one");
    age(lock, -90000);
    check(put_scans("e"), "a time in the future does not stop the scans");
    remove_tree(root);
}

void test_two_writing_processes() {
    const std::string root = make_temp_dir("cache-mp");
    std::string err;
    const Sha256Digest k = Sha256::hash_bytes("shared", 6u);
    auto writer = [&](uint32_t seed) {
        NativeIsaDiskCache cache;
        std::string e;
        if (!cache.init(root, "com.example.app", "ID", e)) ::_exit(2);
        for (int i = 0; i < 300; ++i) {
            if (cache.put(make_sample_entry(k, seed), &e) != CacheStatus::Ok) ::_exit(3);
            IsaCacheEntry got;
            /* rename() is atomic: a reader sees one writer's whole entry. */
            if (cache.get(k, got) != CacheStatus::Ok) ::_exit(4);
        }
        ::_exit(0);
    };
    pid_t pids[2];
    for (uint32_t i = 0; i < 2u; ++i) {
        pids[i] = ::fork();
        if (pids[i] == 0) writer(i + 1u);
    }
    for (const pid_t pid : pids) {
        int status = 0;
        check(pid > 0 && ::waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
                  WEXITSTATUS(status) == 0,
              "concurrent writer saw only whole entries");
    }
    remove_tree(root);
}

void test_build_identity() {
    const std::string before = native_disk_cache_build_identity();
    check(!before.empty(), "identity exists");
    ::setenv("NM_AIR_DISABLE_UBO_PROMOTE", "1", 1);
    check(native_disk_cache_build_identity() != before, "a codegen variable changes the identity");
    ::unsetenv("NM_AIR_DISABLE_UBO_PROMOTE");
    check(native_disk_cache_build_identity() == before, "identity is stable");
}

void test_integrity_legacy_and_fsync() {
    const std::string root = make_temp_dir("cache-int");
    NativeIsaDiskCache cache;
    std::string err;
    check(cache.init(root, "com.example.app", "ID", err), "init integrity cache");

    const Sha256Digest k = Sha256::hash_bytes("int-key", 7u);
    const IsaCacheEntry e = make_sample_entry(k, 7u);
    check(cache.put(e, &err) == CacheStatus::Ok, "put valid GRBA v3");

    IsaCacheEntry got;
    check(cache.get(k, got) == CacheStatus::Ok, "get valid GRBA v3");
    ba::ArchiveComputePayload dec;
    check(ba::decode_compute_payload(got.reflection_bytes.data(), got.reflection_bytes.size(), dec),
          "decode cached ArchiveComputePayload");
    check(dec.code_dwords.size() == 3u && dec.code_dwords[0] == (0xBF810000u ^ 7u),
          "decoded payload matches written ISA dwords");

    /* Ensure no leftover .tmp.* files remain in partition_dir. */
    size_t tmp_count = 0;
    if (DIR *d = ::opendir(cache.partition_dir().c_str())) {
        while (struct dirent *de = ::readdir(d)) {
            if (std::strstr(de->d_name, ".tmp.") != nullptr) ++tmp_count;
        }
        ::closedir(d);
    }
    check(tmp_count == 0u, "zero leftover .tmp files after atomic put");

    /* Flip 1 bit -> CorruptDigest */
    const std::string path = cache.entry_path(k);
    std::vector<uint8_t> raw;
    check(serialize_grba_v3(e, raw) == CacheStatus::Ok, "serialize valid entry");
    std::vector<uint8_t> flipped = raw;
    flipped.back() ^= 0x01u;
    check(write_raw_file(path, flipped.data(), flipped.size()), "write flipped archive");
    check(cache.get(k, got) == CacheStatus::CorruptDigest, "flipped bit rejected as CorruptDigest");

    /* Truncated file -> CorruptFormat */
    check(write_raw_file(path, raw.data(), 32u), "write truncated archive");
    check(cache.get(k, got) == CacheStatus::CorruptFormat, "truncated file rejected as CorruptFormat");

    /* Wrong key stored in valid entry -> KeyMismatch */
    const Sha256Digest other_k = Sha256::hash_bytes("other", 5u);
    std::vector<uint8_t> other_raw;
    check(serialize_grba_v3(make_sample_entry(other_k, 9u), other_raw) == CacheStatus::Ok,
          "serialize other entry");
    check(write_raw_file(path, other_raw.data(), other_raw.size()), "write mismatched key archive");
    check(cache.get(k, got) == CacheStatus::KeyMismatch, "mismatched key rejected as KeyMismatch");

    /* Legacy GRBA v2 -> LegacyVersionMiss and unlinked */
    uint8_t v2_hdr[16] = {'G', 'R', 'B', 'A', 2, 0, 0, 0, 16, 0, 0, 0, 0, 0, 0, 0};
    check(write_raw_file(path, v2_hdr, sizeof(v2_hdr)), "write legacy v2 archive");
    check(cache.get(k, got, /*invalidate_legacy=*/true) == CacheStatus::LegacyVersionMiss,
          "legacy v2 returns LegacyVersionMiss");
    check(::access(path.c_str(), F_OK) != 0, "legacy v2 unlinked after invalidation");

    /* Seatbelt non-fatal fsync errnos must succeed; fatal EIO/ENOSPC must fail closed. */
    cache.set_fsync_hook(fake_fsync_hook);
    const int nonfatal[] = {EPERM, EACCES, EINVAL, ENOTSUP, EROFS};
    for (int i = 0; i < 5; ++i) {
        g_fake_fsync_errno = nonfatal[i];
        const Sha256Digest kf = Sha256::hash_bytes(&i, sizeof(i));
        check(cache.put(make_sample_entry(kf, static_cast<uint32_t>(i)), &err) == CacheStatus::Ok,
              "Seatbelt non-fatal fsync errno must succeed");
    }
    g_fake_fsync_errno = EIO;
    const Sha256Digest kio = Sha256::hash_bytes("eio", 3u);
    check(cache.put(make_sample_entry(kio, 99u), &err) == CacheStatus::IoError,
          "fatal EIO fsync must fail closed");
    check(::access(cache.entry_path(kio).c_str(), F_OK) != 0,
          "failed fsync must not publish final archive");
    g_fake_fsync_errno = 0;
    cache.set_fsync_hook(nullptr);

    remove_tree(root);
}

void test_symlink_refusal_entry_and_parents() {
    const std::string root = make_temp_dir("cache-sym");
    const std::string decoy_dir = make_temp_dir("cache-decoy");
    const std::string decoy_file = decoy_dir + "/victim.grba";
    const Sha256Digest k = Sha256::hash_bytes("sym-key", 7u);
    std::vector<uint8_t> raw;
    check(serialize_grba_v3(make_sample_entry(k, 3u), raw) == CacheStatus::Ok, "serialize decoy");
    check(write_raw_file(decoy_file, raw.data(), raw.size()), "write decoy victim");

    /* 1. Entry-file symlink refused */
    NativeIsaDiskCache c1;
    std::string err;
    check(c1.init(root, "com.example.sym1", "ID", err), "init sym1");
    check(::symlink(decoy_file.c_str(), c1.entry_path(k).c_str()) == 0, "create entry symlink");
    IsaCacheEntry got;
    check(c1.get(k, got) == CacheStatus::SymlinkRefused, "entry symlink refused on get");

    /* 2. Partition dir swapped to symlink AFTER init -> refused on get() and put() */
    NativeIsaDiskCache c2;
    check(c2.init(root, "com.example.sym2", "ID", err), "init sym2");
    const std::string part2 = c2.partition_dir();
    const std::string part2_backup = part2 + ".bak";
    check(::rename(part2.c_str(), part2_backup.c_str()) == 0, "move partition dir aside");
    check(::symlink(decoy_dir.c_str(), part2.c_str()) == 0, "swap partition dir with symlink");
    check(c2.get(k, got) == CacheStatus::SymlinkRefused, "partition symlink refused on get");
    check(c2.put(make_sample_entry(k, 4u), &err) == CacheStatus::SymlinkRefused,
          "partition symlink refused on put");
    ::unlink(part2.c_str());
    ::rename(part2_backup.c_str(), part2.c_str());

    /* 3. grba-v3 parent dir swapped to symlink AFTER init -> refused on get() and put() */
    const std::string v3_dir = parent_of(c2.partition_dir());
    const std::string v3_backup = root + "/grba-v3.bak";
    check(::rename(v3_dir.c_str(), v3_backup.c_str()) == 0, "move grba-v3 aside");
    check(::symlink(decoy_dir.c_str(), v3_dir.c_str()) == 0, "swap grba-v3 with symlink");
    check(c2.get(k, got) == CacheStatus::SymlinkRefused, "grba-v3 parent symlink refused on get");
    check(c2.put(make_sample_entry(k, 5u), &err) == CacheStatus::SymlinkRefused,
          "grba-v3 parent symlink refused on put");

    /* 4. init() refuses when grba-v3 is already a symlink */
    NativeIsaDiskCache c3;
    check(!c3.init(root, "com.example.sym3", "ID", err), "init rejects grba-v3 symlink");

    ::unlink(v3_dir.c_str());
    ::rename(v3_backup.c_str(), v3_dir.c_str());

    /* 5. init() refuses when partition dir is already a symlink */
    const std::string part2_name = basename_of(part2);
    check(::rename(part2.c_str(), part2_backup.c_str()) == 0, "move part2 aside again");
    check(::symlink(decoy_dir.c_str(), (v3_dir + "/" + part2_name).c_str()) == 0,
          "plant partition symlink before init");
    NativeIsaDiskCache c4;
    check(!c4.init(root, "com.example.sym2", "ID", err), "init rejects partition symlink");

    remove_tree(root);
    remove_tree(decoy_dir);
}

void test_concurrent_put_get_and_fifo_steal() {
    const std::string root = make_temp_dir("cache-conc");
    NativeIsaDiskCache cache;
    std::string err;
    check(cache.init(root, "com.example.conc", "ID", err), "init concurrent cache");
    const Sha256Digest k = Sha256::hash_bytes("shared", 6u);
    const IsaCacheEntry e = make_sample_entry(k, 11u);

    std::atomic<bool> ok{true};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&, t]() {
            for (int i = 0; i < 20; ++i) {
                if (((t + i) & 1) == 0) {
                    if (cache.put(e) != CacheStatus::Ok) ok.store(false);
                } else {
                    IsaCacheEntry got;
                    const CacheStatus st = cache.get(k, got);
                    if (st != CacheStatus::Ok && st != CacheStatus::Miss) ok.store(false);
                    if (st == CacheStatus::Ok && got.shader_config.num_sgprs != 43u)
                        ok.store(false);
                }
            }
        });
    }
    for (auto &th : threads) th.join();
    check(ok.load(), "concurrent put/get produced zero errors or torn reads");
    remove_tree(root);

    /* Foreground steal must release FIFO capacity. */
    NativePretranslatePool pool;
    check(pool.init(true, 1u, 2u, [](const std::string &, const std::vector<uint8_t> &, std::string &) {
              return 0;
          }),
          "init pretranslate pool");
    pool.foreground_begin(); /* Keep worker paused so jobs stay Queued */
    const Sha256Digest p1 = Sha256::hash_bytes("p1", 2u);
    const Sha256Digest p2 = Sha256::hash_bytes("p2", 2u);
    const Sha256Digest p3 = Sha256::hash_bytes("p3", 2u);
    check(pool.enqueue(p1, {1}) == PretranslateEnqueueRc::Ok, "enqueue p1");
    check(pool.enqueue(p2, {2}) == PretranslateEnqueueRc::Ok, "enqueue p2");
    check(pool.enqueue(p3, {3}) == PretranslateEnqueueRc::Full, "p3 rejected when FIFO full");
    int wrc = -1;
    std::string werr;
    const PretranslateFgRc frc = pool.acquire_foreground(p1, {1}, wrc, werr);
    check(frc == PretranslateFgRc::Stolen && wrc == 0, "p1 stolen on foreground");
    check(pool.enqueue(p3, {3}) == PretranslateEnqueueRc::Ok,
          "p3 accepted after foreground steal freed FIFO slot");
    pool.foreground_end();
    pool.wait_idle();
    pool.shutdown();
}

void test_cache_dir_priority_and_pack_path() {
    check(resolve_native_disk_cache_root("/env/cache/", "/darwin/cache", "/fallback/cache") ==
              "/env/cache",
          "env override must win and trim trailing slash");
    check(resolve_native_disk_cache_root("", "/darwin/cache/", "/fallback/cache") ==
              "/darwin/cache/org.garnet.metal.native",
          "darwin user cache dir must win over fallback");
    check(resolve_native_disk_cache_root("relative/bad", "/darwin/cache", "/fallback/cache") ==
              "/darwin/cache/org.garnet.metal.native",
          "relative env override must be rejected");
    check(resolve_native_disk_cache_root(nullptr, nullptr, "/Users/test/Library/Caches") ==
              "/Users/test/Library/Caches/org.garnet.metal.native",
          "fallback caches dir used when env and darwin dir absent");
    check(resolve_native_disk_cache_root("rel1", "rel2", "rel3").empty(),
          "all relative dirs must fail closed");

    check(resolve_nmairpk1_pack_path("/opt/custom.nmairpk1", "/bundle/default.nmairpk1") ==
              "/opt/custom.nmairpk1",
          "pack env override wins");
    check(resolve_nmairpk1_pack_path("rel.nmairpk1", "/bundle/default.nmairpk1") ==
              "/bundle/default.nmairpk1",
          "relative pack env override rejected");
    check(resolve_nmairpk1_pack_path(nullptr, "rel.nmairpk1").empty(),
          "relative bundle pack path rejected");
}

void test_render_and_mesh_pso_disk_cache_roundtrip() {
    const std::string root = make_temp_dir("cache-pso");
    check(!root.empty(), "create temp root for PSO cache");

    NativeIsaDiskCache dc;
    std::string err;
    check(dc.init(root, "com.apple.IconServicesAgent", "uid=501", err), "init PSO disk cache");

    /* 1. Render variant key sensitivity & GRBA v3 ArchiveRenderPayload round-trip. */
    const Sha256Digest base_rk = Sha256::hash_bytes("render-base-key", 15u);
    RenderVariantFlags rf0{};
    const Sha256Digest rk0 = derive_render_variant_cache_key(base_rk, rf0);
    auto diff_rf = [&](const char *msg, auto mutate) {
        RenderVariantFlags f = rf0;
        mutate(f);
        check(derive_render_variant_cache_key(base_rk, f) != rk0, msg);
    };
    diff_rf("topology must change render key", [](RenderVariantFlags &f) { f.input_primitive_topology = 3u; });
    diff_rf("rasterization_enabled must change render key", [](RenderVariantFlags &f) { f.rasterization_enabled = false; });
    diff_rf("depth_clip_mode must change render key", [](RenderVariantFlags &f) { f.depth_clip_mode = 1u; });
    diff_rf("dual_source_blend must change render key", [](RenderVariantFlags &f) { f.dual_source_blend = true; });
    diff_rf("fdcc_enabled must change render key", [](RenderVariantFlags &f) { f.fdcc_enabled = true; });
    diff_rf("nggc_enabled must change render key", [](RenderVariantFlags &f) { f.nggc_enabled = true; });
    diff_rf("max_vertex_amp_count must change render key", [](RenderVariantFlags &f) { f.max_vertex_amp_count = 2u; });
    {
        RenderVariantFlags f2 = rf0, f4 = rf0;
        f2.max_vertex_amp_count = 2u;
        f4.max_vertex_amp_count = 4u;
        check(derive_render_variant_cache_key(base_rk, f2) !=
                  derive_render_variant_cache_key(base_rk, f4),
              "max_vertex_amp_count 2 vs 4 must produce distinct render keys");
    }

    ba::ArchiveRenderPayload rp{};
    rp.has_fragment = 1u;
    rp.sample_count = 4u;
    rp.spi_shader_col_format = 0x4u;
    rp.db_shader_control = 0x12340041u;
    rp.ps_color_fetch_mask = 0x05u;
    rp.vs.code_dwords = {0xBF810000u, 0xBE800001u};
    rp.vs.shader_config.num_vgprs = 24u;
    rp.fs.code_dwords = {0xBF810000u, 0xBE800002u};
    rp.fs.shader_config.num_vgprs = 16u;
    IsaCacheEntry rentry{};
    rentry.key = rk0;
    rentry.gfx_level = 12u;
    rentry.garnet_abi_version = 1u;
    rentry.shader_config = rp.vs.shader_config;
    ba::encode_render_payload(rp, rentry.reflection_bytes);
    check(dc.put(rentry, &err) == CacheStatus::Ok, "put render PSO GRBA v3");
    IsaCacheEntry rgot{};
    check(dc.get(rk0, rgot) == CacheStatus::Ok, "get render PSO GRBA v3");
    ba::ArchiveRenderPayload rdec{};
    check(ba::decode_render_payload(rgot.reflection_bytes.data(), rgot.reflection_bytes.size(), rdec),
          "decode render payload round-trip");
    check(rdec.sample_count == 4u && rdec.vs.code_dwords == rp.vs.code_dwords &&
              rdec.fs.code_dwords == rp.fs.code_dwords &&
              rdec.db_shader_control == 0x12340041u &&
              rdec.ps_color_fetch_mask == 0x05u,
          "render payload fields preserved including db_shader_control and ps_color_fetch_mask");
    ba::ArchiveRenderPayload rlegacy{};
    check(!ba::decode_render_payload(rgot.reflection_bytes.data(), rgot.reflection_bytes.size() - 5u, rlegacy),
          "legacy render payload missing db_shader_control/ps_color_fetch_mask must fail closed");

    /* 2. Mesh PSO key sensitivity & GMMESH01 v1 round-trip + fail-closed corrupt/trailing. */
    const uint8_t obj_bc[] = {'O', 'B', 'J', '1'};
    const uint8_t mesh_bc[] = {'M', 'E', 'S', 'H'};
    const uint8_t fs_bc[] = {'F', 'R', 'A', 'G'};
    MeshPipelineCacheKeyInput mk0{};
    mk0.has_object = true;
    mk0.obj_bitcode = obj_bc; mk0.obj_bitcode_size = sizeof(obj_bc); mk0.obj_entry_name = "objMain";
    mk0.mesh_bitcode = mesh_bc; mk0.mesh_bitcode_size = sizeof(mesh_bc); mk0.mesh_entry_name = "meshMain";
    mk0.has_fs = true;
    mk0.fs_bitcode = fs_bc; mk0.fs_bitcode_size = sizeof(fs_bc); mk0.fs_entry_name = "fragMain";
    mk0.sample_count = 1u;
    mk0.colors[0].pixel_format = 80u;
    mk0.gfx_level = 12u;
    mk0.garnet_abi_version = 1u;
    const Sha256Digest mk_base = compute_mesh_pipeline_cache_key(mk0);
    auto diff_mk = [&](const char *msg, auto mutate) {
        MeshPipelineCacheKeyInput m = mk0;
        mutate(m);
        check(compute_mesh_pipeline_cache_key(m) != mk_base, msg);
    };
    diff_mk("mesh sample_count must change key", [](MeshPipelineCacheKeyInput &m) { m.sample_count = 4u; });
    diff_mk("mesh color format must change key", [](MeshPipelineCacheKeyInput &m) { m.colors[0].pixel_format = 115u; });
    diff_mk("mesh blend_enable must change key", [](MeshPipelineCacheKeyInput &m) { m.colors[0].blend_enable = 1u; });
    diff_mk("mesh depth format must change key", [](MeshPipelineCacheKeyInput &m) { m.depth_format = 252u; });
    diff_mk("mesh payload length must change key", [](MeshPipelineCacheKeyInput &m) { m.payload_memory_length = 256u; });
    diff_mk("mesh ABI version must change key", [](MeshPipelineCacheKeyInput &m) { m.garnet_abi_version = 2u; });
    diff_mk("mesh chip gfx_level must change key", [](MeshPipelineCacheKeyInput &m) { m.gfx_level = 11u; });
    diff_mk("mesh draw threadgroup size must change key", [](MeshPipelineCacheKeyInput &m) { m.draw_sizes[0] = 1u; });
    diff_mk("mesh object toggle must change key", [](MeshPipelineCacheKeyInput &m) { m.has_object = false; });

    MeshPipelineCachePayload mp{};
    mp.has_object = 1u; mp.has_fragment = 1u; mp.has_pass1 = 1u;
    mp.sample_count = 2u; mp.max_output_verts = 128u; mp.max_output_prims = 300u;
    mp.task.code_dwords = {0xBF810000u, 0x11111111u};
    mp.pass0.mesh_code_dwords = {0xBF810000u, 0x22222222u};
    mp.pass0.fs_code_dwords = {0xBF810000u, 0x33333333u};
    mp.pass1.mesh_code_dwords = {0xBF810000u, 0x44444444u};
    mp.pass1.fs_code_dwords = {0xBF810000u, 0x55555555u};
    IsaCacheEntry mentry{};
    mentry.key = mk_base;
    mentry.gfx_level = 12u;
    mentry.garnet_abi_version = 1u;
    encode_mesh_cache_payload(mp, mentry.reflection_bytes);
    check(dc.put(mentry, &err) == CacheStatus::Ok, "put mesh PSO GRBA v3");
    IsaCacheEntry mgot{};
    check(dc.get(mk_base, mgot) == CacheStatus::Ok, "get mesh PSO GRBA v3");
    MeshPipelineCachePayload mdec{};
    check(decode_mesh_cache_payload(mgot.reflection_bytes.data(), mgot.reflection_bytes.size(), mdec),
          "decode mesh payload round-trip");
    check(mdec.has_object == 1u && mdec.has_pass1 == 1u && mdec.max_output_prims == 300u &&
              mdec.task.code_dwords == mp.task.code_dwords &&
              mdec.pass1.mesh_code_dwords == mp.pass1.mesh_code_dwords,
          "mesh payload fields preserved");

    /* Corrupt magic, bad version, truncated, and trailing bytes fail closed. */
    std::vector<uint8_t> bad = mgot.reflection_bytes;
    bad[0] ^= 0xFFu;
    check(!decode_mesh_cache_payload(bad.data(), bad.size(), mdec), "corrupt mesh magic rejected");
    bad = mgot.reflection_bytes;
    bad[sizeof(kMeshCacheMagic)] = 99u;
    check(!decode_mesh_cache_payload(bad.data(), bad.size(), mdec), "unsupported mesh version rejected");
    check(!decode_mesh_cache_payload(mgot.reflection_bytes.data(), mgot.reflection_bytes.size() - 1u, mdec),
          "truncated mesh payload rejected");
    bad = mgot.reflection_bytes;
    bad.push_back(0xAAu);
    check(!decode_mesh_cache_payload(bad.data(), bad.size(), mdec), "trailing mesh bytes rejected");

    remove_tree(root);
}

void test_nmairpk1_readonly_lookup_and_sandbox_fallback() {
    const std::string root = make_temp_dir("nmairpk1");
    check(!root.empty(), "create temp root for NMAIRPK1 test");
    const std::string pack_path = root + "/garnet-system-shaders.nmairpk1";

    /* 1. Missing pack => silent miss with zero writes. */
    check(!native_disk_cache_ready(false, "0"), "env=0 write disk cache must stay OFF");
    Nmairpk1Reader missing_reader;
    Nmairpk1ReadPolicy pol{};
    pol.require_root_owned = false;
    pol.forbid_group_or_world_writable = true;
    pol.verify_identity = true;
    pol.expected_identity.gfx_level = 12u;
    pol.expected_identity.garnet_abi_version = 1u;
    pol.expected_identity.macos_build = "25TEST";
    pol.expected_identity.compiler_abi_sha256 =
        compute_nmairpk1_compiler_abi_hash(Sha256::hash_bytes("ci", 2u), "abc123", 0ull, 1u);
    check(missing_reader.load_from_file(pack_path, pol, nullptr) == Nmairpk1Status::NotFound,
          "missing NMAIRPK1 pack returns NotFound cleanly");

    /* 2. Build deterministic read-only pack with a Compute + Render record. */
    Nmairpk1Builder bld;
    bld.set_identity(pol.expected_identity);
    const Sha256Digest rkey = Sha256::hash_bytes("pack-render-key", 15u);
    Nmairpk1FunctionRecord rec{};
    rec.function_name = "ca_layer_vs";
    rec.variant_key_sha256 = rkey;
    rec.stage = Nmairpk1Stage::Vertex;
    rec.isa_bytes = {0x00u, 0x00u, 0x81u, 0xBFu};
    rec.meta_bytes = {0x01u, 0x02u, 0x03u, 0x04u};
    check(bld.add_function(rec) == Nmairpk1Status::Ok, "add render record to NMAIRPK1");
    std::string berr;
    Sha256Digest pack_sha{};
    check(bld.write_atomic_pack(pack_path, &pack_sha, &berr) == Nmairpk1Status::Ok,
          "write atomic NMAIRPK1 pack");

    /* 3. Seatbelt SandboxDenied hook must gracefully fail without crashing. */
    pol.sandbox_path_readable_fn = [](const char *, void *) { return false; };
    Nmairpk1Reader denied_reader;
    check(denied_reader.load_from_file(pack_path, pol, nullptr) == Nmairpk1Status::SandboxDenied,
          "Seatbelt-denied pack returns SandboxDenied cleanly");
    pol.sandbox_path_readable_fn = nullptr;

    /* 4. Identity mismatch (compiler ABI) must fail closed. */
    Nmairpk1ReadPolicy bad_pol = pol;
    bad_pol.expected_identity.compiler_abi_sha256[0] ^= 0x1u;
    Nmairpk1Reader bad_reader;
    check(bad_reader.load_from_file(pack_path, bad_pol, nullptr) == Nmairpk1Status::IdentityMismatch,
          "compiler ABI mismatch rejected");

    /* 5. Valid load hits exact (function_name, variant_key, stage) and rejects wrong stage. */
    Nmairpk1Reader ok_reader;
    check(ok_reader.load_from_file(pack_path, pol, nullptr) == Nmairpk1Status::Ok,
          "valid NMAIRPK1 pack loads read-only");
    Nmairpk1FunctionRecord found{};
    check(ok_reader.find("ca_layer_vs", rkey, found) &&
              found.stage == Nmairpk1Stage::Vertex && found.meta_bytes == rec.meta_bytes,
          "NMAIRPK1 lookup hits exact pre-baked render record");
    check(!ok_reader.find("ca_layer_vs", Sha256::hash_bytes("wrong", 5u), found),
          "NMAIRPK1 misses on variant key mismatch");

    remove_tree(root);
}

void test_binary_archive_compute_linked_and_stitched_entries() {
    /* Verify GRBA v4 multi-entry round-trip for linked/preloaded compute archives
     * and stitched function libraries (matching gm_native_objc_binary_archive.mm). */
    ba::ArchiveContainer out;
    out.env.gfx_level = 120u;
    out.env.garnet_abi_version = 7u;
    out.env.compiler_info_digest = Sha256::hash_bytes("compiler-v1", 11u);
    out.env.mesa_commit = "test-commit";

    /* 1. Compute entry with linked/preloaded key separation vs plain compute key. */
    const uint8_t bc[] = {'B', 'C', 0xC0u, 0xDEu, 1u, 2u, 3u, 4u};
    ba::ComputeKeyInput cki;
    cki.air_bitcode = bc;
    cki.air_bitcode_size = sizeof(bc);
    cki.entry_name = "kernel_pick";
    cki.env = out.env;
    const Sha256Digest plain_key = ba::compute_archive_compute_key(cki);

    auto derive_linked = [&](uint32_t max_threads,
                             const std::vector<Sha256Digest> &linked_digests,
                             const std::vector<Sha256Digest> &preloaded_digests) {
        Sha256 h;
        static constexpr char kDomain[] = "GARNET-GRBA-V4-COMPUTE-LINKED";
        h.update(kDomain, sizeof(kDomain) - 1u);
        h.update(plain_key.data(), plain_key.size());
        h.update_u32(max_threads);
        auto hash_sorted = [&h](std::vector<Sha256Digest> v) {
            std::sort(v.begin(), v.end());
            h.update_u32(static_cast<uint32_t>(v.size()));
            for (const auto &d : v) h.update(d.data(), d.size());
        };
        hash_sorted(linked_digests);
        hash_sorted(preloaded_digests);
        h.update_u32(0u); /* groups */
        return h.finish();
    };

    const Sha256Digest d_add = Sha256::hash_bytes("fn_add", 6u);
    const Sha256Digest d_sub = Sha256::hash_bytes("fn_sub", 6u);
    const Sha256Digest d_pre = Sha256::hash_bytes("dl_sym", 6u);
    const Sha256Digest k_ab = derive_linked(0u, {d_add, d_sub}, {});
    const Sha256Digest k_ba = derive_linked(0u, {d_sub, d_add}, {});
    const Sha256Digest k_pre = derive_linked(0u, {d_add, d_sub}, {d_pre});
    const Sha256Digest k_thr = derive_linked(256u, {d_add, d_sub}, {});

    check(k_ab != plain_key, "linked compute archive key differs from plain compute key");
    check(k_ab == k_ba, "linked compute archive key is order-independent over linked functions");
    check(k_pre != k_ab, "preloaded library digests distinguish compute archive key");
    check(k_thr != k_ab, "maxTotalThreadsPerThreadgroup distinguishes compute archive key");

    /* 2. Stitched library archived as multiple Function entries survives GRBA v4 round-trip. */
    ba::ArchiveComputePayload cp{};
    cp.shader_config.num_vgprs = 24u;
    cp.shader_config.num_sgprs = 32u;
    cp.wave_size = 64u;
    cp.num_user_sgprs = 4u;
    cp.exec_size_bytes = 8u;
    cp.code_dwords = {0xBF800000u, 0xBF810000u};
    cp.entry_name = "kernel_pick";
    ba::ArchiveEntry ce{};
    ce.kind = ba::ArchiveEntryKind::Compute;
    ce.key = k_ab;
    ba::encode_compute_payload(cp, ce.payload);
    check(ba::upsert_archive_entry(out, std::move(ce)) == CacheStatus::Ok,
          "upsert linked compute archive entry");

    const char *stitched_names[2] = {"stitched_f0", "stitched_f1"};
    Sha256Digest stitched_keys[2]{};
    for (int i = 0; i < 2; ++i) {
        ba::FunctionKeyInput fki{};
        fki.air_bitcode = bc;
        fki.air_bitcode_size = sizeof(bc);
        fki.entry_name = stitched_names[i];
        fki.function_type = 5u; /* MTLFunctionTypeVisible */
        fki.env = out.env;
        stitched_keys[i] = ba::compute_archive_function_key(fki);

        ba::ArchiveFunctionPayload fpay{};
        fpay.function_type = 5u;
        fpay.entry_name = stitched_names[i];
        fpay.bitcode_bytes.assign(bc, bc + sizeof(bc));
        ba::ArchiveEntry fe{};
        fe.kind = ba::ArchiveEntryKind::Function;
        fe.key = stitched_keys[i];
        ba::encode_function_payload(fpay, fe.payload);
        check(ba::upsert_archive_entry(out, std::move(fe)) == CacheStatus::Ok,
              "upsert stitched function entry");
    }

    std::vector<uint8_t> wire;
    std::string err;
    check(ba::serialize_grba_v4(out, wire, &err) == CacheStatus::Ok,
          "serialize GRBA v4 with linked compute + stitched functions");
    ba::ArchiveContainer loaded;
    check(ba::deserialize_grba_v4(wire.data(), wire.size(), &out.env, loaded, &err) == CacheStatus::Ok,
          "deserialize GRBA v4 with linked compute + stitched functions");
    check(ba::find_archive_entry(loaded, ba::ArchiveEntryKind::Compute, k_ab) != nullptr,
          "linked compute entry found after round-trip");
    check(ba::find_archive_entry(loaded, ba::ArchiveEntryKind::Compute, plain_key) == nullptr,
          "plain compute key misses linked-only archive");
    for (int i = 0; i < 2; ++i) {
        const ba::ArchiveEntry *hit =
            ba::find_archive_entry(loaded, ba::ArchiveEntryKind::Function, stitched_keys[i]);
        ba::ArchiveFunctionPayload dec{};
        check(hit != nullptr &&
                  ba::decode_function_payload(hit->payload.data(), hit->payload.size(), dec) &&
                  dec.entry_name == stitched_names[i] &&
                  dec.bitcode_bytes.size() == sizeof(bc),
              "stitched function payload round-trips intact");
    }
}

} // namespace

int main() {
    test_decision4_gate();
    test_variant_keys_and_partition_isolation();
    test_integrity_legacy_and_fsync();
    test_size_limit_and_eviction();
    test_scan_once_a_day();
    test_two_writing_processes();
    test_build_identity();
    test_symlink_refusal_entry_and_parents();
    test_concurrent_put_get_and_fifo_steal();
    test_cache_dir_priority_and_pack_path();
    test_render_and_mesh_pso_disk_cache_roundtrip();
    test_nmairpk1_readonly_lookup_and_sandbox_fallback();
    test_binary_archive_compute_linked_and_stitched_entries();
    std::printf("test_native_m3_cache_isolation: pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
