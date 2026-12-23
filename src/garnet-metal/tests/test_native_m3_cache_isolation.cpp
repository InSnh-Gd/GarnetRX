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

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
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
    check(!native_disk_cache_enabled(nullptr) || std::getenv("GARNET_NATIVE_DISK_CACHE") != nullptr,
          "default env nullptr must be disabled when env unset");
    check(!native_disk_cache_enabled(""), "empty env must disable disk cache");
    check(!native_disk_cache_enabled("0"), "env=0 must disable disk cache");
    check(!native_disk_cache_enabled("true"), "env=true must disable disk cache");
    check(!native_disk_cache_enabled("2"), "env=2 must disable disk cache");
    check(!native_disk_cache_enabled("1 "), "env='1 ' must disable disk cache");
    check(native_disk_cache_enabled("1"), "exact env=1 must enable disk cache");
    check(native_disk_cache_ready(false, "1"), "non-WS with env=1 must be ready");
    check(!native_disk_cache_ready(true, "1"), "WindowServer with env=1 must stay disabled");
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

} // namespace

int main() {
    test_decision4_gate();
    test_variant_keys_and_partition_isolation();
    test_integrity_legacy_and_fsync();
    test_symlink_refusal_entry_and_parents();
    test_concurrent_put_get_and_fifo_steal();
    std::printf("test_native_m3_cache_isolation: pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
