/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_cache.cpp - Pure-native "GRBA" v3 atomic disk ISA cache and
 * background gm_pretranslate worker pool with atomic foreground preemption.
 */
#include "gm_native_ws_policy.h"
#include "gm_native_cache.h"

#if __has_include("garnet_mesa_abi_flags.h")
#include "garnet_mesa_abi_flags.h"
#endif

#if !defined(GARNET_CACHE_NO_MESA_HEADERS)
#include "amd/common/ac_binary.h"
#include "amd/common/ac_gpu_info.h"
#endif

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/file.h>
#include <unistd.h>
#ifdef __APPLE__
#include <crt_externs.h>
#include <dlfcn.h>
#include <mach-o/loader.h>
#endif

namespace gm::native {

namespace {

inline uint32_t rotr32(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}

inline uint32_t get_le32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8u) |
           (static_cast<uint32_t>(p[2]) << 16u) |
           (static_cast<uint32_t>(p[3]) << 24u);
}

inline uint64_t get_le64(const uint8_t *p) {
    return static_cast<uint64_t>(get_le32(p)) |
           (static_cast<uint64_t>(get_le32(p + 4)) << 32u);
}

inline void put_le32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
}

inline void put_le64(uint8_t *p, uint64_t v) {
    put_le32(p, static_cast<uint32_t>(v & 0xFFFFFFFFull));
    put_le32(p + 4, static_cast<uint32_t>(v >> 32u));
}

/*
 * "GRBA" v3 wire header layout (128 bytes, little-endian):
 *   0..3   : magic "GRBA"
 *   4..7   : format_version (3)
 *   8..11  : header_size (128)
 *   12..15 : flags (0)
 *   16..19 : gfx_level
 *   20..23 : garnet_abi_version
 *   24..55 : key_sha256 (32 B)
 *   56..63 : elf_size (uint64_t)
 *   64..71 : reflection_size (uint64_t)
 *   72..79 : total_size (uint64_t)
 *   80..95 : reserved (zero)
 *   96..127: integrity_sha256 (32 B) covering header[0..96) + body[128..total_size)
 *
 * Body immediately follows at offset 128:
 *   [NativeShaderConfig (64 B)][elf_bytes (elf_size)][reflection_bytes (reflection_size)]
 */
constexpr size_t kGrbaDigestOffset = 96u;
constexpr size_t kGrbaV4DigestOffset = 128u;
constexpr uint32_t kGrbaFlagHasElf = (1u << 0);

bool ensure_dir_no_symlink(const std::string &path, mode_t mode = 0700) {
    if (::mkdir(path.c_str(), mode) != 0 && errno != EEXIST)
        return false;
    struct stat st = {};
    if (::lstat(path.c_str(), &st) != 0)
        return false;
    return S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode);
}

int open_versioned_partition_dir_fd(const std::string &root_dir,
                                    const char *subdir_name,
                                    const std::string &part_hex,
                                    CacheStatus &out_status) {
    out_status = CacheStatus::IoError;
    if (root_dir.empty() || !subdir_name || !subdir_name[0] || part_hex.empty()) {
        out_status = CacheStatus::InvalidArg;
        return -1;
    }
    const std::string v_path = (root_dir.back() == '/')
                                   ? (root_dir + subdir_name)
                                   : (root_dir + "/" + subdir_name);
    struct stat st = {};
    if (::lstat(v_path.c_str(), &st) != 0) {
        out_status = (errno == ENOENT) ? CacheStatus::Miss : CacheStatus::IoError;
        return -1;
    }
    if (S_ISLNK(st.st_mode)) {
        out_status = CacheStatus::SymlinkRefused;
        return -1;
    }
    if (!S_ISDIR(st.st_mode)) {
        out_status = CacheStatus::CorruptFormat;
        return -1;
    }

    const int v_fd = ::open(v_path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (v_fd < 0) {
        if (errno == ELOOP)
            out_status = CacheStatus::SymlinkRefused;
        else if (errno == ENOTDIR)
            out_status = CacheStatus::CorruptFormat;
        else if (errno == ENOENT)
            out_status = CacheStatus::Miss;
        else
            out_status = CacheStatus::IoError;
        return -1;
    }

    struct stat pst = {};
    if (::fstatat(v_fd, part_hex.c_str(), &pst, AT_SYMLINK_NOFOLLOW) != 0) {
        const int saved_errno = errno;
        ::close(v_fd);
        out_status = (saved_errno == ENOENT) ? CacheStatus::Miss : CacheStatus::IoError;
        return -1;
    }
    if (S_ISLNK(pst.st_mode)) {
        ::close(v_fd);
        out_status = CacheStatus::SymlinkRefused;
        return -1;
    }
    if (!S_ISDIR(pst.st_mode)) {
        ::close(v_fd);
        out_status = CacheStatus::CorruptFormat;
        return -1;
    }

    const int part_fd = ::openat(v_fd, part_hex.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    const int saved_errno = errno;
    ::close(v_fd);
    if (part_fd < 0) {
        if (saved_errno == ELOOP)
            out_status = CacheStatus::SymlinkRefused;
        else if (saved_errno == ENOTDIR)
            out_status = CacheStatus::CorruptFormat;
        else if (saved_errno == ENOENT)
            out_status = CacheStatus::Miss;
        else
            out_status = CacheStatus::IoError;
        return -1;
    }
    out_status = CacheStatus::Ok;
    return part_fd;
}

int open_partition_dir_fd(const std::string &root_dir,
                          const std::string &part_hex,
                          CacheStatus &out_status) {
    return open_versioned_partition_dir_fd(root_dir, "grba-v3", part_hex, out_status);
}

bool mkdir_p(const std::string &path, mode_t mode = 0700) {
    if (path.empty())
        return false;
    std::string cur;
    size_t pos = 0;
    if (path[0] == '/') {
        cur = "/";
        pos = 1;
    }
    while (pos <= path.size()) {
        const size_t slash = path.find('/', pos);
        const std::string part = (slash == std::string::npos)
                                     ? path.substr(pos)
                                     : path.substr(pos, slash - pos);
        if (!part.empty()) {
            if (!cur.empty() && cur.back() != '/')
                cur.push_back('/');
            cur += part;
            if (::mkdir(cur.c_str(), mode) != 0 && errno != EEXIST)
                return false;
        }
        if (slash == std::string::npos)
            break;
        pos = slash + 1;
    }
    struct stat st = {};
    return ::lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

std::string compute_prewarm_partition_hex(const PrewarmCacheIdentity &identity,
                                          const std::string &build_identity) {
    Sha256 h;
    static constexpr char kTag[] = "GARNET-PREWARM-PARTITION-V4";
    h.update(kTag, sizeof(kTag) - 1u);
    h.update_u32(identity.family);
    h.update_u32(identity.chip_rev);
    h.update_u32(identity.gfx_level);
    h.update_u32(identity.garnet_abi_version);
    h.update(identity.compiler_info_digest.data(), identity.compiler_info_digest.size());
    h.update_len_str(build_identity);
    return Sha256::to_hex(h.finish()).substr(0u, 32u);
}

bool write_all(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        const ssize_t n = ::write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (n == 0)
            return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

bool read_all(int fd, uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        const ssize_t n = ::read(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (n == 0)
            return false; /* Unexpected EOF / truncation */
        off += static_cast<size_t>(n);
    }
    return true;
}

bool validate_elf_if_present(const uint8_t *elf, size_t len) {
    if (len == 0u)
        return true;
    /* Minimal ELF64 header check + GFX12 mach validation (0x48 Navi44 or 0x4E Navi48). */
    if (len < 64u)
        return false;
    if (elf[0] != 0x7Fu || elf[1] != 'E' || elf[2] != 'L' || elf[3] != 'F')
        return false;
    if (elf[4] != 2u || elf[5] != 1u) /* ELFCLASS64 + ELFDATA2LSB */
        return false;
    const uint32_t e_flags = get_le32(elf + 48u);
    const uint32_t mach = e_flags & 0xFFu;
    return mach == 0x48u || mach == 0x4Eu;
}

void serialize_shader_config(const NativeShaderConfig &cfg, uint8_t out[kGrbaV3ShaderCfgBytes]) {
    put_le32(out + 0,  cfg.num_sgprs);
    put_le32(out + 4,  cfg.num_vgprs);
    put_le32(out + 8,  cfg.num_shared_vgprs);
    put_le32(out + 12, cfg.spilled_sgprs);
    put_le32(out + 16, cfg.spilled_vgprs);
    put_le32(out + 20, cfg.lds_size);
    put_le32(out + 24, cfg.spi_ps_input_ena);
    put_le32(out + 28, cfg.spi_ps_input_addr);
    put_le32(out + 32, cfg.float_mode);
    put_le32(out + 36, cfg.scratch_bytes_per_wave);
    put_le32(out + 40, cfg.rsrc1);
    put_le32(out + 44, cfg.rsrc2);
    put_le32(out + 48, cfg.rsrc3);
    put_le32(out + 52, cfg.flags);
    put_le32(out + 56, cfg.wave_size);
    put_le32(out + 60, cfg.exec_size_bytes);
}

NativeShaderConfig deserialize_shader_config(const uint8_t in[kGrbaV3ShaderCfgBytes]) {
    NativeShaderConfig cfg;
    cfg.num_sgprs = get_le32(in + 0);
    cfg.num_vgprs = get_le32(in + 4);
    cfg.num_shared_vgprs = get_le32(in + 8);
    cfg.spilled_sgprs = get_le32(in + 12);
    cfg.spilled_vgprs = get_le32(in + 16);
    cfg.lds_size = get_le32(in + 20);
    cfg.spi_ps_input_ena = get_le32(in + 24);
    cfg.spi_ps_input_addr = get_le32(in + 28);
    cfg.float_mode = get_le32(in + 32);
    cfg.scratch_bytes_per_wave = get_le32(in + 36);
    cfg.rsrc1 = get_le32(in + 40);
    cfg.rsrc2 = get_le32(in + 44);
    cfg.rsrc3 = get_le32(in + 48);
    cfg.flags = get_le32(in + 52);
    cfg.wave_size = get_le32(in + 56);
    cfg.exec_size_bytes = get_le32(in + 60);
    return cfg;
}

} // namespace

/* ---- SHA-256 ---- */

Sha256::Sha256() {
    state_[0] = 0x6a09e667u;
    state_[1] = 0xbb67ae85u;
    state_[2] = 0x3c6ef372u;
    state_[3] = 0xa54ff53au;
    state_[4] = 0x510e527fu;
    state_[5] = 0x9b05688cu;
    state_[6] = 0x1f83d9abu;
    state_[7] = 0x5be0cd19u;
    bitlen_ = 0ull;
    used_ = 0u;
    std::memset(buf_, 0, sizeof(buf_));
}

void Sha256::transform(const uint8_t block[64]) {
    static constexpr uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
    };

    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = (static_cast<uint32_t>(block[i * 4]) << 24u) |
               (static_cast<uint32_t>(block[i * 4 + 1]) << 16u) |
               (static_cast<uint32_t>(block[i * 4 + 2]) << 8u) |
               static_cast<uint32_t>(block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
        const uint32_t s0 = rotr32(w[i - 15], 7u) ^ rotr32(w[i - 15], 18u) ^ (w[i - 15] >> 3u);
        const uint32_t s1 = rotr32(w[i - 2], 17u) ^ rotr32(w[i - 2], 19u) ^ (w[i - 2] >> 10u);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
    uint32_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];
    for (int i = 0; i < 64; ++i) {
        const uint32_t sigma1 = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
        const uint32_t ch = (e & f) ^ ((~e) & g);
        const uint32_t t1 = h + sigma1 + ch + k[i] + w[i];
        const uint32_t sigma0 = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t t2 = sigma0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    state_[0] += a; state_[1] += b; state_[2] += c; state_[3] += d;
    state_[4] += e; state_[5] += f; state_[6] += g; state_[7] += h;
}

void Sha256::update(const void *data, size_t len) {
    if (!data || len == 0u)
        return;
    const auto *p = static_cast<const uint8_t *>(data);
    bitlen_ += static_cast<uint64_t>(len) * 8ull;
    if (used_ > 0u) {
        const size_t take = std::min(64u - used_, len);
        std::memcpy(buf_ + used_, p, take);
        used_ += take;
        p += take;
        len -= take;
        if (used_ == 64u) {
            transform(buf_);
            used_ = 0u;
        }
    }
    while (len >= 64u) {
        transform(p);
        p += 64u;
        len -= 64u;
    }
    if (len > 0u) {
        std::memcpy(buf_, p, len);
        used_ = len;
    }
}

void Sha256::update_u32(uint32_t v) {
    uint8_t b[4];
    put_le32(b, v);
    update(b, sizeof(b));
}

void Sha256::update_u64(uint64_t v) {
    uint8_t b[8];
    put_le64(b, v);
    update(b, sizeof(b));
}

void Sha256::update_len_bytes(const void *data, size_t len) {
    update_u64(static_cast<uint64_t>(len));
    if (len > 0u && data)
        update(data, len);
}

void Sha256::update_len_str(const std::string &s) {
    update_len_bytes(s.data(), s.size());
}

Sha256Digest Sha256::finish() {
    size_t i = used_;
    buf_[i++] = 0x80u;
    if (i > 56u) {
        std::memset(buf_ + i, 0, 64u - i);
        transform(buf_);
        i = 0u;
    }
    std::memset(buf_ + i, 0, 56u - i);
    for (int j = 0; j < 8; ++j) {
        buf_[56 + j] = static_cast<uint8_t>(bitlen_ >> (56 - j * 8));
    }
    transform(buf_);

    Sha256Digest out = {};
    for (int j = 0; j < 8; ++j) {
        out[static_cast<size_t>(j * 4 + 0)] = static_cast<uint8_t>(state_[j] >> 24u);
        out[static_cast<size_t>(j * 4 + 1)] = static_cast<uint8_t>(state_[j] >> 16u);
        out[static_cast<size_t>(j * 4 + 2)] = static_cast<uint8_t>(state_[j] >> 8u);
        out[static_cast<size_t>(j * 4 + 3)] = static_cast<uint8_t>(state_[j]);
    }
    return out;
}

Sha256Digest Sha256::hash_bytes(const void *data, size_t len) {
    Sha256 h;
    h.update(data, len);
    return h.finish();
}

std::string Sha256::to_hex(const Sha256Digest &d) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(64u);
    for (size_t i = 0; i < d.size(); ++i) {
        out[i * 2u + 0u] = kHex[(d[i] >> 4u) & 0xFu];
        out[i * 2u + 1u] = kHex[d[i] & 0xFu];
    }
    return out;
}

/* ---- Compiler Info Digest & Shader Config ---- */

#if !defined(GARNET_CACHE_NO_MESA_HEADERS)
Sha256Digest compute_compiler_info_digest(const struct ac_compiler_info *info,
                                          uint32_t family,
                                          uint32_t chip_rev) {
    Sha256 h;
    static constexpr char kTag[] = "GRBA-AC-COMPILER-INFO-V4";
    h.update(kTag, sizeof(kTag) - 1u);
    h.update_u32(family);
    h.update_u32(chip_rev);
    if (!info)
        return h.finish();

    h.update_u32(static_cast<uint32_t>(info->gfx_level));
    h.update_u32(info->max_waves_per_simd);
    h.update_u32(info->num_physical_sgprs_per_simd);
    h.update_u32(info->num_physical_wave64_vgprs_per_simd);
    h.update_u32(info->num_simd_per_compute_unit);
    h.update_u32(info->min_sgpr_alloc);
    h.update_u32(info->max_sgpr_alloc);
    h.update_u32(info->sgpr_alloc_granularity);
    h.update_u32(info->min_wave64_vgpr_alloc);
    h.update_u32(info->max_vgpr_alloc);
    h.update_u32(info->wave64_vgpr_alloc_granularity);
    h.update_u32(info->wave64_vgpr_encode_granularity);
    h.update_u32(info->hs_offchip_workgroup_dw_size);

    uint64_t flag_bits = 0ull;
    auto bit = [&](uint32_t v, unsigned pos) {
        if (v)
            flag_bits |= (1ull << pos);
    };
    bit(info->has_lds_bank_count_16, 0);
    bit(info->has_sram_ecc_enabled, 1);
    bit(info->has_point_sample_accel, 2);
    bit(info->has_fast_fma32, 3);
    bit(info->has_fma_mix, 4);
    bit(info->has_mad32, 5);
    bit(info->has_packed_math_16bit, 6);
    bit(info->has_unpacked_d16, 7);
    bit(info->has_accelerated_dot_product, 8);
    bit(info->has_image_bvh_intersect_ray, 9);
    bit(info->has_ngg_passthru_no_msg, 10);
    bit(info->local_invocation_ids_packed, 11);
    bit(info->has_fmask, 12);
    bit(info->has_3d_cube_border_color_mipmap, 13);
    bit(info->conformant_trunc_coord, 14);
    bit(info->has_attr_ring, 15);
    bit(info->smaller_tcs_workgroups, 16);
    bit(info->has_gfx6_mrt_export_bug, 17);
    bit(info->has_lbpw_tcs_wg_bug, 18);
    bit(info->has_vtx_format_alpha_adjust_bug, 19);
    bit(info->has_smem_oob_access_bug, 20);
    bit(info->has_image_load_dcc_bug, 21);
    bit(info->has_ls_vgpr_init_bug, 22);
    bit(info->has_cb_lt16bit_int_clamp_bug, 23);
    bit(info->has_vrs_frag_pos_z_bug, 24);
    bit(info->has_ngg_fully_culled_bug, 25);
    bit(info->has_attr_ring_wait_bug, 26);
    bit(info->has_primid_instancing_bug, 27);
    bit(info->has_cs_regalloc_hang_bug, 28);
    bit(info->has_smem_with_null_prt_bug, 29);
    bit(info->has_desc_resource_level, 30);
    bit(info->has_vrs_ds_export_bug, 31);
    h.update_u64(flag_bits);
    return h.finish();
}

NativeShaderConfig NativeShaderConfig::from_ac_shader_config(const struct ac_shader_config *ac,
                                                             uint32_t wave_size_in,
                                                             uint32_t exec_size_in) {
    NativeShaderConfig out;
    if (!ac)
        return out;
    out.num_sgprs = ac->num_sgprs;
    out.num_vgprs = ac->num_vgprs;
    out.num_shared_vgprs = ac->num_shared_vgprs;
    out.spilled_sgprs = ac->spilled_sgprs;
    out.spilled_vgprs = ac->spilled_vgprs;
    out.lds_size = ac->lds_size;
    out.spi_ps_input_ena = ac->spi_ps_input_ena;
    out.spi_ps_input_addr = ac->spi_ps_input_addr;
    out.float_mode = ac->float_mode;
    out.scratch_bytes_per_wave = ac->scratch_bytes_per_wave;
    out.rsrc1 = ac->rsrc1;
    out.rsrc2 = ac->rsrc2;
    out.rsrc3 = ac->rsrc3;
    out.flags = (ac->wgp_mode ? 1u : 0u) | (ac->mem_ordered ? 2u : 0u);
    out.wave_size = wave_size_in;
    out.exec_size_bytes = exec_size_in;
    return out;
}

void NativeShaderConfig::to_ac_shader_config(struct ac_shader_config *ac) const {
    if (!ac)
        return;
    std::memset(ac, 0, sizeof(*ac));
    ac->num_sgprs = num_sgprs;
    ac->num_vgprs = num_vgprs;
    ac->num_shared_vgprs = num_shared_vgprs;
    ac->spilled_sgprs = spilled_sgprs;
    ac->spilled_vgprs = spilled_vgprs;
    ac->lds_size = lds_size;
    ac->spi_ps_input_ena = spi_ps_input_ena;
    ac->spi_ps_input_addr = spi_ps_input_addr;
    ac->float_mode = float_mode;
    ac->scratch_bytes_per_wave = scratch_bytes_per_wave;
    ac->wgp_mode = (flags & 1u) != 0u;
    ac->mem_ordered = (flags & 2u) != 0u;
    ac->rsrc1 = rsrc1;
    ac->rsrc2 = rsrc2;
    ac->rsrc3 = rsrc3;
}
#endif /* !GARNET_CACHE_NO_MESA_HEADERS */

Sha256Digest compute_isa_cache_key(const IsaCacheKeyInput &in) {
    Sha256 h;
    static constexpr char kDomain[] = "GARNET-GRBA-V3-KEY";
    h.update(kDomain, sizeof(kDomain) - 1u);
    h.update_len_bytes(in.air_bitcode, in.air_bitcode_size);
    h.update_len_str(in.function_name);

    /* Canonicalize function constants by ascending index so ordering never aliases keys. */
    std::vector<const FunctionConstantEntry *> sorted;
    sorted.reserve(in.function_constants.size());
    for (const auto &fc : in.function_constants)
        sorted.push_back(&fc);
    std::sort(sorted.begin(), sorted.end(),
              [](const FunctionConstantEntry *a, const FunctionConstantEntry *b) {
                  if (a->index != b->index)
                      return a->index < b->index;
                  return a->type < b->type;
              });
    h.update_u32(static_cast<uint32_t>(sorted.size()));
    for (const auto *fc : sorted) {
        h.update_u32(fc->index);
        h.update_u32(fc->type);
        h.update_len_bytes(fc->data.data(), fc->data.size());
    }

    h.update_u32(in.gfx_level);
    h.update(in.compiler_info_digest.data(), in.compiler_info_digest.size());
    h.update_len_str(in.mesa_commit);
    h.update_u32(in.garnet_abi_version);
    return h.finish();
}

/* ---- Decision 4 opt-in gate & variant key ---- */

bool native_disk_cache_enabled(const char *env_override) {
    const char *env = env_override ? env_override : std::getenv("GARNET_NATIVE_DISK_CACHE");
    return !(env && env[0] == '0' && env[1] == '\0');
}

bool native_disk_cache_ready(bool is_windowserver, const char *env_override) {
    if (ws_refuses(is_windowserver, WsFeature::DiskCache))
        return false;
    return native_disk_cache_enabled(env_override);
}

Sha256Digest derive_compute_descriptor_cache_key(
    const Sha256Digest &base_key,
    bool support_icb,
    bool thread_group_size_is_multiple,
    uint64_t max_call_stack_depth,
    const std::vector<std::string> &linked_names,
    const std::unordered_map<std::string, std::vector<std::string>> &linked_groups,
    const std::vector<ComputeLinkedTargetKey> &external_targets) {
    Sha256 h;
    const bool has_linked =
        !linked_names.empty() || !linked_groups.empty() || !external_targets.empty();
    if (!has_linked) {
        static constexpr char kDomain[] = "GARNET-GRBA-V3-CS-DESC";
        h.update(kDomain, sizeof(kDomain) - 1u);
    } else {
        static constexpr char kDomainLinked[] = "GARNET-GRBA-V3-CS-DESC-LINKED";
        h.update(kDomainLinked, sizeof(kDomainLinked) - 1u);
    }
    h.update(base_key.data(), base_key.size());
    h.update_u32(support_icb ? 1u : 0u);
    h.update_u32(thread_group_size_is_multiple ? 1u : 0u);
    h.update_u64(max_call_stack_depth);
    if (!has_linked) {
        return h.finish();
    }

    h.update_u32(static_cast<uint32_t>(linked_names.size()));
    for (const auto &n : linked_names) {
        h.update_len_str(n);
    }

    std::vector<std::string> group_keys;
    group_keys.reserve(linked_groups.size());
    for (const auto &kv : linked_groups) {
        group_keys.push_back(kv.first);
    }
    std::sort(group_keys.begin(), group_keys.end());
    h.update_u32(static_cast<uint32_t>(group_keys.size()));
    for (const auto &gk : group_keys) {
        h.update_len_str(gk);
        const auto &members = linked_groups.at(gk);
        h.update_u32(static_cast<uint32_t>(members.size()));
        for (const auto &m : members) {
            h.update_len_str(m);
        }
    }

    h.update_u32(static_cast<uint32_t>(external_targets.size()));
    for (const auto &et : external_targets) {
        h.update_len_str(et.entry_name);
        h.update_len_str(et.link_name);
        h.update_u64(static_cast<uint64_t>(et.bitcode_size));
        Sha256 bc_hash;
        if (et.bitcode && et.bitcode_size > 0u) {
            bc_hash.update(et.bitcode, et.bitcode_size);
        }
        const Sha256Digest bc_digest = bc_hash.finish();
        h.update(bc_digest.data(), bc_digest.size());

        std::vector<const FunctionConstantEntry *> sorted_fc;
        sorted_fc.reserve(et.func_constants.size());
        for (const auto &fc : et.func_constants) {
            sorted_fc.push_back(&fc);
        }
        std::sort(sorted_fc.begin(), sorted_fc.end(),
                  [](const FunctionConstantEntry *a, const FunctionConstantEntry *b) {
                      if (a->index != b->index) return a->index < b->index;
                      return a->type < b->type;
                  });
        h.update_u32(static_cast<uint32_t>(sorted_fc.size()));
        for (const auto *fc : sorted_fc) {
            h.update_u32(fc->index);
            h.update_u32(fc->type);
            h.update_u32(static_cast<uint32_t>(fc->data.size()));
            if (!fc->data.empty()) {
                h.update(fc->data.data(), fc->data.size());
            }
        }
    }
    return h.finish();
}

Sha256Digest derive_compute_variant_cache_key(const Sha256Digest &base_key,
                                              const uint32_t local_size[3],
                                              bool partial,
                                              bool dynamic_wg,
                                              bool rt_sidecar) {
    Sha256 h;
    static constexpr char kDomain[] = "GARNET-GRBA-V3-CS-VAR";
    h.update(kDomain, sizeof(kDomain) - 1u);
    h.update(base_key.data(), base_key.size());
    const uint32_t ls0 = local_size ? local_size[0] : 0u;
    const uint32_t ls1 = local_size ? local_size[1] : 0u;
    const uint32_t ls2 = local_size ? local_size[2] : 0u;
    h.update_u32(ls0);
    h.update_u32(ls1);
    h.update_u32(ls2);
    const uint32_t flags = (partial ? 1u : 0u) |
                           (dynamic_wg ? 2u : 0u) |
                           (rt_sidecar ? 4u : 0u);
    h.update_u32(flags);
    return h.finish();
}

/* ---- "GRBA" v3 Codec ---- */

bool is_seatbelt_nonfatal_fsync_errno(int err) {
    return err == EPERM || err == EACCES || err == EINVAL || err == ENOTSUP || err == EROFS;
}

CacheStatus serialize_grba_v3(const IsaCacheEntry &entry, std::vector<uint8_t> &out_bytes) {
    out_bytes.clear();
    if (!validate_elf_if_present(entry.elf_bytes.data(), entry.elf_bytes.size()))
        return CacheStatus::InvalidArg;

    const uint64_t body_bytes =
        static_cast<uint64_t>(kGrbaV3ShaderCfgBytes) +
        static_cast<uint64_t>(entry.elf_bytes.size()) +
        static_cast<uint64_t>(entry.reflection_bytes.size());
    const uint64_t total_bytes = static_cast<uint64_t>(kGrbaV3HeaderBytes) + body_bytes;
    if (total_bytes > kGrbaV3MaxArchiveBytes)
        return CacheStatus::InvalidArg;

    out_bytes.assign(static_cast<size_t>(total_bytes), 0u);
    uint8_t *p = out_bytes.data();

    std::memcpy(p + 0, kGrbaMagic, 4u);
    put_le32(p + 4, kGrbaVersionV3);
    put_le32(p + 8, kGrbaV3HeaderBytes);
    put_le32(p + 12, entry.elf_bytes.empty() ? 0u : kGrbaFlagHasElf);
    put_le32(p + 16, entry.gfx_level);
    put_le32(p + 20, entry.garnet_abi_version);
    std::memcpy(p + 24, entry.key.data(), 32u);
    put_le64(p + 56, static_cast<uint64_t>(entry.elf_bytes.size()));
    put_le64(p + 64, static_cast<uint64_t>(entry.reflection_bytes.size()));
    put_le64(p + 72, total_bytes);

    uint8_t *body = p + kGrbaV3HeaderBytes;
    serialize_shader_config(entry.shader_config, body);
    size_t off = kGrbaV3ShaderCfgBytes;
    if (!entry.elf_bytes.empty()) {
        std::memcpy(body + off, entry.elf_bytes.data(), entry.elf_bytes.size());
        off += entry.elf_bytes.size();
    }
    if (!entry.reflection_bytes.empty()) {
        std::memcpy(body + off, entry.reflection_bytes.data(), entry.reflection_bytes.size());
    }

    Sha256 h;
    h.update(p, kGrbaDigestOffset);
    h.update(p + kGrbaV3HeaderBytes, static_cast<size_t>(body_bytes));
    const Sha256Digest digest = h.finish();
    std::memcpy(p + kGrbaDigestOffset, digest.data(), 32u);
    return CacheStatus::Ok;
}

CacheStatus deserialize_grba_v3(const uint8_t *data,
                                size_t size,
                                const Sha256Digest *expected_key,
                                IsaCacheEntry &out_entry) {
    out_entry = {};
    if (!data || size < 12u)
        return CacheStatus::CorruptFormat;
    if (std::memcmp(data, kGrbaMagic, 4u) != 0)
        return CacheStatus::CorruptFormat;

    const uint32_t version = get_le32(data + 4);
    if (version < kGrbaVersionV3)
        return CacheStatus::LegacyVersionMiss;
    if (version != kGrbaVersionV3)
        return CacheStatus::CorruptFormat;

    if (size < kGrbaV3HeaderBytes + kGrbaV3ShaderCfgBytes || size > kGrbaV3MaxArchiveBytes)
        return CacheStatus::CorruptFormat;

    const uint32_t hdr_size = get_le32(data + 8);
    if (hdr_size != kGrbaV3HeaderBytes)
        return CacheStatus::CorruptFormat;

    const uint64_t elf_size = get_le64(data + 56);
    const uint64_t refl_size = get_le64(data + 64);
    const uint64_t total_size = get_le64(data + 72);
    if (total_size != static_cast<uint64_t>(size))
        return CacheStatus::CorruptFormat;
    if (elf_size > kGrbaV3MaxArchiveBytes || refl_size > kGrbaV3MaxArchiveBytes)
        return CacheStatus::CorruptFormat;
    if (kGrbaV3HeaderBytes + kGrbaV3ShaderCfgBytes + elf_size + refl_size != total_size)
        return CacheStatus::CorruptFormat;

    /* Full SHA-256 integrity verification over header prefix + entire payload. */
    Sha256 h;
    h.update(data, kGrbaDigestOffset);
    h.update(data + kGrbaV3HeaderBytes, size - kGrbaV3HeaderBytes);
    const Sha256Digest computed = h.finish();
    if (std::memcmp(computed.data(), data + kGrbaDigestOffset, 32u) != 0)
        return CacheStatus::CorruptDigest;

    Sha256Digest stored_key = {};
    std::memcpy(stored_key.data(), data + 24, 32u);
    if (expected_key && stored_key != *expected_key)
        return CacheStatus::KeyMismatch;

    const uint8_t *body = data + kGrbaV3HeaderBytes;
    const uint8_t *elf_ptr = body + kGrbaV3ShaderCfgBytes;
    if (!validate_elf_if_present(elf_ptr, static_cast<size_t>(elf_size)))
        return CacheStatus::CorruptFormat;

    out_entry.key = stored_key;
    out_entry.gfx_level = get_le32(data + 16);
    out_entry.garnet_abi_version = get_le32(data + 20);
    out_entry.shader_config = deserialize_shader_config(body);
    out_entry.elf_bytes.assign(elf_ptr, elf_ptr + static_cast<size_t>(elf_size));
    const uint8_t *refl_ptr = elf_ptr + static_cast<size_t>(elf_size);
    out_entry.reflection_bytes.assign(refl_ptr, refl_ptr + static_cast<size_t>(refl_size));
    return CacheStatus::Ok;
}

/* ---- "GRBA" v4 Prewarm Codec & Read-Only System Prewarm Cache Tier ---- */

CacheStatus serialize_grba_v4(const IsaCacheEntry &entry,
                              const PrewarmCacheIdentity &identity,
                              std::vector<uint8_t> &out_bytes) {
    out_bytes.clear();
    if (identity.gfx_level == 0u || identity.garnet_abi_version == 0u)
        return CacheStatus::InvalidArg;
    if (entry.gfx_level != 0u && entry.gfx_level != identity.gfx_level)
        return CacheStatus::InvalidArg;
    if (entry.garnet_abi_version != 0u &&
        entry.garnet_abi_version != identity.garnet_abi_version)
        return CacheStatus::InvalidArg;
    if (!validate_elf_if_present(entry.elf_bytes.data(), entry.elf_bytes.size()))
        return CacheStatus::InvalidArg;

    const uint64_t body_bytes =
        static_cast<uint64_t>(kGrbaV3ShaderCfgBytes) +
        static_cast<uint64_t>(entry.elf_bytes.size()) +
        static_cast<uint64_t>(entry.reflection_bytes.size());
    const uint64_t total_bytes = static_cast<uint64_t>(kPrewarmGrbaV4HeaderBytes) + body_bytes;
    if (total_bytes > kGrbaV3MaxArchiveBytes)
        return CacheStatus::InvalidArg;

    out_bytes.assign(static_cast<size_t>(total_bytes), 0u);
    uint8_t *p = out_bytes.data();

    std::memcpy(p + 0, kGrbaMagic, 4u);
    put_le32(p + 4, kPrewarmGrbaVersionV4);
    put_le32(p + 8, kPrewarmGrbaV4HeaderBytes);
    put_le32(p + 12, entry.elf_bytes.empty() ? 0u : kGrbaFlagHasElf);
    put_le32(p + 16, identity.gfx_level);
    put_le32(p + 20, identity.garnet_abi_version);
    put_le32(p + 24, identity.family);
    put_le32(p + 28, identity.chip_rev);
    std::memcpy(p + 32, identity.compiler_info_digest.data(), 32u);
    std::memcpy(p + 64, entry.key.data(), 32u);
    put_le64(p + 96, static_cast<uint64_t>(entry.elf_bytes.size()));
    put_le64(p + 104, static_cast<uint64_t>(entry.reflection_bytes.size()));
    put_le64(p + 112, total_bytes);
    /* bytes 120..127 remain zero (reserved). */

    uint8_t *body = p + kPrewarmGrbaV4HeaderBytes;
    serialize_shader_config(entry.shader_config, body);
    size_t off = kGrbaV3ShaderCfgBytes;
    if (!entry.elf_bytes.empty()) {
        std::memcpy(body + off, entry.elf_bytes.data(), entry.elf_bytes.size());
        off += entry.elf_bytes.size();
    }
    if (!entry.reflection_bytes.empty()) {
        std::memcpy(body + off, entry.reflection_bytes.data(), entry.reflection_bytes.size());
    }

    Sha256 h;
    h.update(p, kGrbaV4DigestOffset);
    h.update(p + kPrewarmGrbaV4HeaderBytes, static_cast<size_t>(body_bytes));
    const Sha256Digest digest = h.finish();
    std::memcpy(p + kGrbaV4DigestOffset, digest.data(), 32u);
    return CacheStatus::Ok;
}

CacheStatus deserialize_grba_v4(const uint8_t *data,
                                size_t size,
                                const Sha256Digest *expected_key,
                                const PrewarmCacheIdentity *expected_identity,
                                IsaCacheEntry &out_entry,
                                PrewarmCacheIdentity *out_identity) {
    out_entry = {};
    if (out_identity)
        *out_identity = {};
    if (!data || size < 12u)
        return CacheStatus::CorruptFormat;
    if (std::memcmp(data, kGrbaMagic, 4u) != 0)
        return CacheStatus::CorruptFormat;

    const uint32_t version = get_le32(data + 4);
    if (version < kPrewarmGrbaVersionV4)
        return CacheStatus::LegacyVersionMiss;
    if (version != kPrewarmGrbaVersionV4)
        return CacheStatus::CorruptFormat;

    if (size < kPrewarmGrbaV4HeaderBytes + kGrbaV3ShaderCfgBytes || size > kGrbaV3MaxArchiveBytes)
        return CacheStatus::CorruptFormat;

    const uint32_t hdr_size = get_le32(data + 8);
    if (hdr_size != kPrewarmGrbaV4HeaderBytes)
        return CacheStatus::CorruptFormat;
    if (get_le64(data + 120) != 0ull)
        return CacheStatus::CorruptFormat;

    const uint64_t elf_size = get_le64(data + 96);
    const uint64_t refl_size = get_le64(data + 104);
    const uint64_t total_size = get_le64(data + 112);
    if (total_size != static_cast<uint64_t>(size))
        return CacheStatus::CorruptFormat;
    if (elf_size > kGrbaV3MaxArchiveBytes || refl_size > kGrbaV3MaxArchiveBytes)
        return CacheStatus::CorruptFormat;
    if (kPrewarmGrbaV4HeaderBytes + kGrbaV3ShaderCfgBytes + elf_size + refl_size != total_size)
        return CacheStatus::CorruptFormat;

    Sha256 h;
    h.update(data, kGrbaV4DigestOffset);
    h.update(data + kPrewarmGrbaV4HeaderBytes, size - kPrewarmGrbaV4HeaderBytes);
    const Sha256Digest computed = h.finish();
    if (std::memcmp(computed.data(), data + kGrbaV4DigestOffset, 32u) != 0)
        return CacheStatus::CorruptDigest;

    PrewarmCacheIdentity stored_id{};
    stored_id.gfx_level = get_le32(data + 16);
    stored_id.garnet_abi_version = get_le32(data + 20);
    stored_id.family = get_le32(data + 24);
    stored_id.chip_rev = get_le32(data + 28);
    std::memcpy(stored_id.compiler_info_digest.data(), data + 32, 32u);

    if (expected_identity && stored_id != *expected_identity)
        return CacheStatus::KeyMismatch;

    Sha256Digest stored_key{};
    std::memcpy(stored_key.data(), data + 64, 32u);
    if (expected_key && stored_key != *expected_key)
        return CacheStatus::KeyMismatch;

    const uint8_t *body = data + kPrewarmGrbaV4HeaderBytes;
    const uint8_t *elf_ptr = body + kGrbaV3ShaderCfgBytes;
    if (!validate_elf_if_present(elf_ptr, static_cast<size_t>(elf_size)))
        return CacheStatus::CorruptFormat;

    out_entry.key = stored_key;
    out_entry.gfx_level = stored_id.gfx_level;
    out_entry.garnet_abi_version = stored_id.garnet_abi_version;
    out_entry.shader_config = deserialize_shader_config(body);
    out_entry.elf_bytes.assign(elf_ptr, elf_ptr + static_cast<size_t>(elf_size));
    const uint8_t *refl_ptr = elf_ptr + static_cast<size_t>(elf_size);
    out_entry.reflection_bytes.assign(refl_ptr, refl_ptr + static_cast<size_t>(refl_size));
    if (out_identity)
        *out_identity = stored_id;
    return CacheStatus::Ok;
}

bool PrewarmPsoDiskCache::init_readonly(const std::string &root_dir,
                                        const PrewarmCacheIdentity &identity,
                                        const std::string &build_identity,
                                        std::string &out_error) {
    initialized_ = false;
    writable_ = false;
    root_dir_.clear();
    part_hex_.clear();
    partition_dir_.clear();
    identity_ = {};

    if (root_dir.empty() || root_dir[0] != '/') {
        out_error = "prewarm cache root_dir must be an absolute path";
        return false;
    }
    if (identity.gfx_level == 0u || identity.garnet_abi_version == 0u) {
        out_error = "invalid prewarm cache identity";
        return false;
    }
    struct stat rst = {};
    if (::lstat(root_dir.c_str(), &rst) != 0) {
        out_error = "prewarm cache root directory unavailable";
        return false;
    }
    if (S_ISLNK(rst.st_mode) || !S_ISDIR(rst.st_mode)) {
        out_error = "refused symlink or non-directory prewarm cache root";
        return false;
    }

    const std::string part_hex = compute_prewarm_partition_hex(identity, build_identity);
    CacheStatus dir_st = CacheStatus::IoError;
    const int dirfd = open_versioned_partition_dir_fd(root_dir, "grba-v4", part_hex, dir_st);
    if (dirfd < 0) {
        out_error = (dir_st == CacheStatus::SymlinkRefused)
                        ? "refused symlink in prewarm cache directory"
                        : "prewarm cache partition unavailable";
        return false;
    }
    ::close(dirfd);

    root_dir_ = root_dir;
    part_hex_ = part_hex;
    partition_dir_ = (root_dir.back() == '/')
                         ? (root_dir + "grba-v4/" + part_hex)
                         : (root_dir + "/grba-v4/" + part_hex);
    identity_ = identity;
    writable_ = false;
    initialized_ = true;
    return true;
}

bool PrewarmPsoDiskCache::init_writable(const std::string &root_dir,
                                        const PrewarmCacheIdentity &identity,
                                        const std::string &build_identity,
                                        std::string &out_error) {
    initialized_ = false;
    writable_ = false;
    root_dir_.clear();
    part_hex_.clear();
    partition_dir_.clear();
    identity_ = {};

    if (root_dir.empty() || root_dir[0] != '/') {
        out_error = "prewarm cache root_dir must be an absolute path";
        return false;
    }
    if (identity.gfx_level == 0u || identity.garnet_abi_version == 0u) {
        out_error = "invalid prewarm cache identity";
        return false;
    }
    if (!mkdir_p(root_dir, 0755)) {
        out_error = "failed to create prewarm cache root directory";
        return false;
    }
    struct stat rst = {};
    if (::lstat(root_dir.c_str(), &rst) != 0 || S_ISLNK(rst.st_mode) || !S_ISDIR(rst.st_mode)) {
        out_error = "refused symlink or invalid prewarm cache root directory";
        return false;
    }
    const std::string v4_dir = (root_dir.back() == '/')
                                   ? (root_dir + "grba-v4")
                                   : (root_dir + "/grba-v4");
    if (!ensure_dir_no_symlink(v4_dir, 0755)) {
        out_error = "refused symlink or invalid grba-v4 prewarm parent directory";
        return false;
    }
    if (::chmod(v4_dir.c_str(), 0755) != 0) {
        out_error = "failed to set 0755 permissions on grba-v4 prewarm parent directory";
        return false;
    }
    const std::string part_hex = compute_prewarm_partition_hex(identity, build_identity);
    const std::string dir = v4_dir + "/" + part_hex;
    if (!ensure_dir_no_symlink(dir, 0755)) {
        out_error = "refused symlink or invalid grba-v4 prewarm partition directory";
        return false;
    }
    if (::chmod(dir.c_str(), 0755) != 0) {
        out_error = "failed to set 0755 permissions on grba-v4 prewarm partition directory";
        return false;
    }

    root_dir_ = root_dir;
    part_hex_ = part_hex;
    partition_dir_ = dir;
    identity_ = identity;
    writable_ = true;
    initialized_ = true;
    return true;
}

std::string PrewarmPsoDiskCache::entry_path(const Sha256Digest &key) const {
    return partition_dir_ + "/" + Sha256::to_hex(key) + ".grba";
}

CacheStatus PrewarmPsoDiskCache::get(const Sha256Digest &key, IsaCacheEntry &out_entry) const {
    out_entry = {};
    if (!initialized_)
        return CacheStatus::InvalidArg;

    CacheStatus dir_st = CacheStatus::IoError;
    const int dirfd = open_versioned_partition_dir_fd(root_dir_, "grba-v4", part_hex_, dir_st);
    if (dirfd < 0)
        return dir_st;

    const std::string entry_name = Sha256::to_hex(key) + ".grba";
    const int fd = ::openat(dirfd, entry_name.c_str(), O_RDONLY | O_NOFOLLOW);
    ::close(dirfd);
    if (fd < 0) {
        if (errno == ENOENT)
            return CacheStatus::Miss;
        if (errno == ELOOP)
            return CacheStatus::SymlinkRefused;
        return CacheStatus::IoError;
    }

    struct stat st = {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return CacheStatus::CorruptFormat;
    }
    if (st.st_size < 12 || static_cast<uint64_t>(st.st_size) > kGrbaV3MaxArchiveBytes) {
        ::close(fd);
        return CacheStatus::CorruptFormat;
    }

    /* Strictly read-only: no futimes, no unlink, zero mmap. */
    std::vector<uint8_t> buf(static_cast<size_t>(st.st_size));
    const bool ok = read_all(fd, buf.data(), buf.size());
    ::close(fd);
    if (!ok)
        return CacheStatus::IoError;

    return deserialize_grba_v4(buf.data(), buf.size(), &key, &identity_, out_entry, nullptr);
}

CacheStatus PrewarmPsoDiskCache::put(const IsaCacheEntry &entry, std::string *out_error) {
    if (!initialized_ || !writable_) {
        if (out_error)
            *out_error = "PrewarmPsoDiskCache is not writable";
        return CacheStatus::InvalidArg;
    }

    std::vector<uint8_t> bytes;
    const CacheStatus ser = serialize_grba_v4(entry, identity_, bytes);
    if (ser != CacheStatus::Ok) {
        if (out_error)
            *out_error = "serialize_grba_v4 failed";
        return ser;
    }

    CacheStatus dir_st = CacheStatus::IoError;
    const int dirfd = open_versioned_partition_dir_fd(root_dir_, "grba-v4", part_hex_, dir_st);
    if (dirfd < 0) {
        if (out_error)
            *out_error = "refused symlink or unavailable prewarm cache directory";
        return dir_st;
    }

    const std::string final_name = Sha256::to_hex(entry.key) + ".grba";
    const pid_t pid = ::getpid();
    int fd = -1;
    std::string tmp_name;
    for (int attempt = 0; attempt < 32; ++attempt) {
        const uint64_t nonce = tmp_nonce_.fetch_add(1u, std::memory_order_relaxed);
        char suffix[64];
        std::snprintf(suffix, sizeof(suffix), ".tmp.%ld.%llu",
                      static_cast<long>(pid), static_cast<unsigned long long>(nonce));
        tmp_name = final_name + suffix;
        fd = ::openat(dirfd, tmp_name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
        if (fd >= 0)
            break;
        if (errno != EEXIST) {
            const int saved = errno;
            ::close(dirfd);
            if (out_error)
                *out_error = "atomic prewarm temp file create failed";
            return (saved == ELOOP) ? CacheStatus::SymlinkRefused : CacheStatus::IoError;
        }
    }
    if (fd < 0) {
        ::close(dirfd);
        if (out_error)
            *out_error = "exhausted unique prewarm temp filenames";
        return CacheStatus::IoError;
    }

    const bool wrote = write_all(fd, bytes.data(), bytes.size());
    if (!wrote) {
        ::close(fd);
        ::unlinkat(dirfd, tmp_name.c_str(), 0);
        ::close(dirfd);
        if (out_error)
            *out_error = "write() failed while writing GRBA v4 prewarm entry";
        return CacheStatus::IoError;
    }

    if (::fchmod(fd, 0644) != 0) {
        ::close(fd);
        ::unlinkat(dirfd, tmp_name.c_str(), 0);
        ::close(dirfd);
        if (out_error)
            *out_error = "fchmod() failed for GRBA v4 prewarm entry";
        return CacheStatus::IoError;
    }

    const int fsync_rc = fsync_fn_ ? fsync_fn_(fd) : ::fsync(fd);
    if (fsync_rc != 0 && !is_seatbelt_nonfatal_fsync_errno(errno)) {
        ::close(fd);
        ::unlinkat(dirfd, tmp_name.c_str(), 0);
        ::close(dirfd);
        if (out_error)
            *out_error = "fsync() failed with fatal I/O error";
        return CacheStatus::IoError;
    }

    if (::close(fd) != 0) {
        ::unlinkat(dirfd, tmp_name.c_str(), 0);
        ::close(dirfd);
        if (out_error)
            *out_error = "close() failed while committing GRBA v4 prewarm entry";
        return CacheStatus::IoError;
    }

    if (::renameat(dirfd, tmp_name.c_str(), dirfd, final_name.c_str()) != 0) {
        ::unlinkat(dirfd, tmp_name.c_str(), 0);
        ::close(dirfd);
        if (out_error)
            *out_error = "atomic rename() failed for GRBA v4 prewarm entry";
        return CacheStatus::IoError;
    }
    ::close(dirfd);
    return CacheStatus::Ok;
}

/* ---- NativeIsaDiskCache ---- */

bool NativeIsaDiskCache::init(const std::string &root_dir,
                              const std::string &bundle_id,
                              const std::string &codesign_identity,
                              std::string &out_error) {
    initialized_ = false;
    root_dir_.clear();
    part_hex_.clear();
    partition_dir_.clear();
    if (root_dir.empty()) {
        out_error = "empty cache root_dir";
        return false;
    }

    /* Partition cache namespace by SHA-256(bundle_id, codesign_identity) to prevent
     * cross-application collisions and eliminate untrusted path characters (.. / /). */
    Sha256 h;
    static constexpr char kPartTag[] = "GARNET-CACHE-PARTITION-V3";
    h.update(kPartTag, sizeof(kPartTag) - 1u);
    h.update_len_str(bundle_id.empty() ? std::string("unknown.bundle") : bundle_id);
    h.update_len_str(codesign_identity);
    const std::string part_hex = Sha256::to_hex(h.finish()).substr(0u, 32u);

    /* Create root_dir if missing, then strictly reject symlinks at BOTH grba-v3
     * and the hashed partition directory so O_NOFOLLOW cannot be bypassed via
     * parent-directory symlink swaps. */
    if (!mkdir_p(root_dir)) {
        out_error = "failed to create cache root directory";
        return false;
    }
    const std::string v3_dir = (root_dir.back() == '/')
                                   ? (root_dir + "grba-v3")
                                   : (root_dir + "/grba-v3");
    if (!ensure_dir_no_symlink(v3_dir)) {
        out_error = "refused symlink or invalid grba-v3 cache parent directory";
        return false;
    }
    const std::string dir = v3_dir + "/" + part_hex;
    if (!ensure_dir_no_symlink(dir)) {
        out_error = "refused symlink or invalid partitioned ISA cache directory";
        return false;
    }

    root_dir_ = root_dir;
    part_hex_ = part_hex;
    partition_dir_ = dir;
    initialized_ = true;
    return true;
}

std::string native_disk_cache_build_identity() {
    std::string uuid;
#ifdef __APPLE__
    Dl_info info{};
    if (!::dladdr(reinterpret_cast<const void *>(&native_disk_cache_build_identity), &info) ||
        !info.dli_fbase)
        return {};
    const auto *mh = static_cast<const struct mach_header_64 *>(info.dli_fbase);
    if (mh->magic != MH_MAGIC_64)
        return {};
    const auto *cmd = reinterpret_cast<const struct load_command *>(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds && cmd->cmdsize >= sizeof(*cmd); ++i) {
        if (cmd->cmd == LC_UUID && cmd->cmdsize >= sizeof(struct uuid_command)) {
            const auto *uc = reinterpret_cast<const struct uuid_command *>(cmd);
            static constexpr char kHex[] = "0123456789abcdef";
            for (const uint8_t b : uc->uuid) {
                uuid += kHex[b >> 4];
                uuid += kHex[b & 0xf];
            }
            break;
        }
        cmd = reinterpret_cast<const struct load_command *>(
            reinterpret_cast<const uint8_t *>(cmd) + cmd->cmdsize);
    }
    char **env = *_NSGetEnviron();
#else
    uuid = "host";
    char **env = ::environ;
#endif
    if (uuid.empty())
        return {};

    std::vector<std::string> vars;
    for (; env && *env; ++env) {
        /* Runtime/cache-control and prewarm env vars do not affect generated machine code. */
        bool skip = false;
        for (const char *ignored : {
                 "GARNET_ALLOW=",
                 "GARNET_NATIVE_DISK_CACHE=",
                 "GARNET_NATIVE_DISK_CACHE_DIR=",
                 "GARNET_PSO_PREWARM_",
                 "GARNET_SKIP_SHADER_PREWARM=",
                 "GARNET_SHADER_PREWARM_BIN=",
             }) {
            if (std::strncmp(*env, ignored, std::strlen(ignored)) == 0) {
                skip = true;
                break;
            }
        }
        if (skip)
            continue;
        for (const char *prefix : {"GARNET_", "NM_AIR_", "ACO_", "NIR_", "AMD_"}) {
            if (std::strncmp(*env, prefix, std::strlen(prefix)) == 0) {
                vars.emplace_back(*env);
                break;
            }
        }
    }
    std::sort(vars.begin(), vars.end());
    std::string identity = "build=" + uuid;
    for (const std::string &var : vars)
        identity += "|" + var;
    return identity;
}

std::string NativeIsaDiskCache::entry_path(const Sha256Digest &key) const {
    return partition_dir_ + "/" + Sha256::to_hex(key) + ".grba";
}

CacheStatus NativeIsaDiskCache::put(const IsaCacheEntry &entry, std::string *out_error) {
    if (!initialized_) {
        if (out_error)
            *out_error = "NativeIsaDiskCache is not initialized";
        return CacheStatus::InvalidArg;
    }

    std::vector<uint8_t> bytes;
    const CacheStatus ser = serialize_grba_v3(entry, bytes);
    if (ser != CacheStatus::Ok) {
        if (out_error)
            *out_error = "serialize_grba_v3 failed";
        return ser;
    }

    CacheStatus dir_st = CacheStatus::IoError;
    const int dirfd = open_partition_dir_fd(root_dir_, part_hex_, dir_st);
    if (dirfd < 0) {
        if (out_error)
            *out_error = "refused symlink or unavailable ISA cache directory";
        return dir_st;
    }

    const std::string final_name = Sha256::to_hex(entry.key) + ".grba";
    const pid_t pid = ::getpid();

    int fd = -1;
    std::string tmp_name;
    for (int attempt = 0; attempt < 32; ++attempt) {
        const uint64_t nonce = tmp_nonce_.fetch_add(1u, std::memory_order_relaxed);
        char suffix[64];
        std::snprintf(suffix, sizeof(suffix), ".tmp.%ld.%llu",
                      static_cast<long>(pid), static_cast<unsigned long long>(nonce));
        tmp_name = final_name + suffix;
        fd = ::openat(dirfd, tmp_name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (fd >= 0)
            break;
        if (errno != EEXIST) {
            const int saved = errno;
            ::close(dirfd);
            if (out_error)
                *out_error = "atomic temp file create failed";
            return (saved == ELOOP) ? CacheStatus::SymlinkRefused : CacheStatus::IoError;
        }
    }
    if (fd < 0) {
        ::close(dirfd);
        if (out_error)
            *out_error = "exhausted unique temp filenames";
        return CacheStatus::IoError;
    }

    const bool wrote = write_all(fd, bytes.data(), bytes.size());
    if (!wrote) {
        ::close(fd);
        ::unlinkat(dirfd, tmp_name.c_str(), 0);
        ::close(dirfd);
        if (out_error)
            *out_error = "write() failed while writing GRBA v3 cache entry";
        return CacheStatus::IoError;
    }

    const int fsync_rc = fsync_fn_ ? fsync_fn_(fd) : ::fsync(fd);
    if (fsync_rc != 0 && !is_seatbelt_nonfatal_fsync_errno(errno)) {
        ::close(fd);
        ::unlinkat(dirfd, tmp_name.c_str(), 0);
        ::close(dirfd);
        if (out_error)
            *out_error = "fsync() failed with fatal I/O error";
        return CacheStatus::IoError;
    }

    if (::close(fd) != 0) {
        ::unlinkat(dirfd, tmp_name.c_str(), 0);
        ::close(dirfd);
        if (out_error)
            *out_error = "close() failed while committing GRBA v3 cache entry";
        return CacheStatus::IoError;
    }

    if (::renameat(dirfd, tmp_name.c_str(), dirfd, final_name.c_str()) != 0) {
        ::unlinkat(dirfd, tmp_name.c_str(), 0);
        ::close(dirfd);
        if (out_error)
            *out_error = "atomic rename() failed for GRBA v3 cache entry";
        return CacheStatus::IoError;
    }
    ::close(dirfd);

    /* The scan reads every file: 0.16 s for 33,000 files. One process a day pays for it, and a process
     * that wrote an eighth of the limit. */
    written_since_trim_ += bytes.size();
    if (written_since_trim_ > max_bytes_ / 8u || (!trimmed_ && trim_is_due()))
        trim();
    trimmed_ = true;
    return CacheStatus::Ok;
}

/* The lock file carries the time of the last scan by any process. */
bool NativeIsaDiskCache::trim_is_due() const {
    struct stat st = {};
    const std::string lock = partition_dir_.substr(0, partition_dir_.rfind('/')) + "/.trim.lock";
    if (::lstat(lock.c_str(), &st) != 0)
        return true;
    const time_t now = ::time(nullptr);
    return st.st_mtime > now || now - st.st_mtime >= 86400;
}

void NativeIsaDiskCache::trim() {
    if (!initialized_)
        return;

    const std::string v3 = partition_dir_.substr(0, partition_dir_.rfind('/'));
    const std::string trim_lock_path = v3 + "/.trim.lock";
    const int trim_lock_fd = ::open(trim_lock_path.c_str(), O_CREAT | O_RDWR, 0600);
    if (trim_lock_fd < 0)
        return;
    if (::flock(trim_lock_fd, LOCK_EX | LOCK_NB) != 0) {
        ::close(trim_lock_fd);
        return;
    }
    struct TrimLockGuard {
        int fd;
        ~TrimLockGuard() {
            (void)::flock(fd, LOCK_UN);
            ::close(fd);
        }
    } trim_lock{trim_lock_fd};

    (void)::futimes(trim_lock_fd, nullptr);
    written_since_trim_ = 0;

    struct File {
        std::string path;
        time_t mtime;
        uint64_t size;
    };
    std::vector<File> files;
    uint64_t total = 0;
    const time_t now = ::time(nullptr);
    DIR *top = ::opendir(v3.c_str());
    if (!top)
        return;
    while (const dirent *part = ::readdir(top)) {
        if (part->d_name[0] == '.')
            continue;
        const std::string dir = v3 + "/" + part->d_name;
        struct stat dst = {};
        if (::lstat(dir.c_str(), &dst) != 0 || !S_ISDIR(dst.st_mode))
            continue;
        DIR *d = ::opendir(dir.c_str());
        if (!d)
            continue;
        size_t live = 0;
        while (const dirent *de = ::readdir(d)) {
            const std::string name = de->d_name;
            const std::string path = dir + "/" + name;
            struct stat st = {};
            if (::lstat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
                continue;
            if (name.find(".grba.tmp.") != std::string::npos) {
                /* A writer that died before its rename() leaves one of these behind. */
                if (now - st.st_mtime > 3600)
                    ::unlink(path.c_str());
                else
                    ++live;
                continue;
            }
            if (name.size() < 5u || name.compare(name.size() - 5u, 5u, ".grba") != 0)
                continue;
            ++live;
            files.push_back({path, st.st_mtime, static_cast<uint64_t>(st.st_size)});
            total += static_cast<uint64_t>(st.st_size);
        }
        ::closedir(d);
        /* Partitions of old builds, once emptied. rmdir() refuses a directory that is not empty. */
        if (live == 0 && dir != partition_dir_ && now - dst.st_mtime > 86400)
            ::rmdir(dir.c_str());
    }
    ::closedir(top);

    if (total <= max_bytes_)
        return;
    std::sort(files.begin(), files.end(),
              [](const File &a, const File &b) { return a.mtime < b.mtime; });
    const uint64_t target = max_bytes_ / 5u * 4u;
    for (const File &f : files) {
        if (total <= target)
            break;
        /* Another process may have removed it already; either way it is gone. */
        ::unlink(f.path.c_str());
        total -= f.size;
    }
}

CacheStatus NativeIsaDiskCache::get(const Sha256Digest &key,
                                    IsaCacheEntry &out_entry,
                                    bool invalidate_legacy) {
    out_entry = {};
    if (!initialized_)
        return CacheStatus::InvalidArg;

    CacheStatus dir_st = CacheStatus::IoError;
    const int dirfd = open_partition_dir_fd(root_dir_, part_hex_, dir_st);
    if (dirfd < 0) {
        if (dir_st == CacheStatus::Miss && readonly_prewarm_ &&
            readonly_prewarm_->is_initialized() && pso_prewarm_cache_enabled()) {
            const CacheStatus pst = readonly_prewarm_->get(key, out_entry);
            if (pst == CacheStatus::Ok)
                return CacheStatus::Ok;
        }
        return dir_st;
    }

    const std::string entry_name = Sha256::to_hex(key) + ".grba";
    const int fd = ::openat(dirfd, entry_name.c_str(), O_RDONLY | O_NOFOLLOW);
    if (fd < 0) {
        const int saved = errno;
        ::close(dirfd);
        if (saved == ENOENT) {
            if (readonly_prewarm_ && readonly_prewarm_->is_initialized() &&
                pso_prewarm_cache_enabled()) {
                const CacheStatus pst = readonly_prewarm_->get(key, out_entry);
                if (pst == CacheStatus::Ok)
                    return CacheStatus::Ok;
            }
            return CacheStatus::Miss;
        }
        if (saved == ELOOP)
            return CacheStatus::SymlinkRefused;
        return CacheStatus::IoError;
    }

    struct stat st = {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        ::close(dirfd);
        return CacheStatus::CorruptFormat;
    }
    if (st.st_size < 12 || static_cast<uint64_t>(st.st_size) > kGrbaV3MaxArchiveBytes) {
        ::close(fd);
        ::close(dirfd);
        return CacheStatus::CorruptFormat;
    }

    /* Regular read() into heap buffer; never mmap writable cache files. */
    std::vector<uint8_t> buf(static_cast<size_t>(st.st_size));
    const bool ok = read_all(fd, buf.data(), buf.size());
    /* The modification time is the last use, which is what trim() orders by. */
    if (ok && ::time(nullptr) - st.st_mtime > 3600)
        (void)::futimes(fd, nullptr);
    ::close(fd);
    if (!ok) {
        ::close(dirfd);
        return CacheStatus::IoError;
    }

    const CacheStatus status = deserialize_grba_v3(buf.data(), buf.size(), &key, out_entry);
    if (status == CacheStatus::LegacyVersionMiss && invalidate_legacy) {
        /* Best-effort removal of superseded legacy v1/v2 archive. */
        ::unlinkat(dirfd, entry_name.c_str(), 0);
    }
    ::close(dirfd);
    return status;
}

/* ---- Background gm_pretranslate Worker Pool ---- */

bool pretranslate_should_enable(bool is_windowserver,
                                bool is_sandboxed,
                                const char *env_override) {
    if (is_windowserver || is_sandboxed)
        return false;
    const char *env = env_override ? env_override : std::getenv("GARNET_PRETRANSLATE");
    if (env && env[0] == '0' && env[1] == '\0')
        return false;
    return true;
}

/* NativePretranslatePool methods are implemented inline in gm_native_cache.h
 * with lazy worker thread startup on first valid enqueue(). */

namespace {

inline bool is_abs_nonempty(const char *p) {
    return p != nullptr && p[0] == '/';
}

inline std::string join_cache_subdir(const char *base_dir) {
    std::string dir(base_dir);
    while (dir.size() > 1u && dir.back() == '/') {
        dir.pop_back();
    }
    if (dir == "/") {
        return "/org.garnet.metal.native";
    }
    return dir + "/org.garnet.metal.native";
}

void hash_func_constants(Sha256 &h, const std::vector<FunctionConstantEntry> &fcs) {
    std::vector<const FunctionConstantEntry *> sorted;
    sorted.reserve(fcs.size());
    for (const auto &fc : fcs) {
        sorted.push_back(&fc);
    }
    std::sort(sorted.begin(), sorted.end(),
              [](const FunctionConstantEntry *a, const FunctionConstantEntry *b) {
                  if (a->index != b->index) return a->index < b->index;
                  return a->type < b->type;
              });
    h.update_u32(static_cast<uint32_t>(sorted.size()));
    for (const auto *fc : sorted) {
        h.update_u32(fc->index);
        h.update_u32(fc->type);
        h.update_len_bytes(fc->data.data(), fc->data.size());
    }
}

void hash_color_key(Sha256 &h, const MeshCacheColorKey &c) {
    h.update_u32(c.pixel_format);
    h.update(&c.blend_enable, 1u);
    h.update(&c.write_mask, 1u);
    h.update_u32(c.src_rgb);
    h.update_u32(c.dst_rgb);
    h.update_u32(c.op_rgb);
    h.update_u32(c.src_alpha);
    h.update_u32(c.dst_alpha);
    h.update_u32(c.op_alpha);
}

void push_u8(std::vector<uint8_t> &out, uint8_t v) { out.push_back(v); }
void push_u32(std::vector<uint8_t> &out, uint32_t v) {
    uint8_t b[4];
    put_le32(b, v);
    out.insert(out.end(), b, b + 4);
}
void push_u32_vec(std::vector<uint8_t> &out, const std::vector<uint32_t> &v) {
    push_u32(out, static_cast<uint32_t>(v.size()));
    for (uint32_t x : v) push_u32(out, x);
}
void push_samplers(std::vector<uint8_t> &out, const std::vector<std::array<uint32_t, 4>> &s) {
    push_u32(out, static_cast<uint32_t>(s.size()));
    for (const auto &e : s) {
        for (uint32_t w : e) push_u32(out, w);
    }
}
void push_mesh_pso(std::vector<uint8_t> &out, const MeshCachePsoRegs &p) {
    push_u32(out, p.gs_rsrc1); push_u32(out, p.gs_rsrc2);
    push_u32(out, p.gs_rsrc3); push_u32(out, p.gs_rsrc4);
    push_u32(out, p.ps_rsrc1); push_u32(out, p.ps_rsrc2);
    push_u32(out, p.ps_rsrc3); push_u32(out, p.ps_rsrc4);
    push_u8(out, p.gs_wave32); push_u8(out, p.ps_wave32);
    push_u32(out, p.spi_gs_out_config_ps); push_u32(out, p.spi_shader_idx_format);
    push_u32(out, p.spi_shader_pos_format); push_u32(out, p.spi_shader_z_format);
    push_u32(out, p.spi_shader_col_format); push_u32(out, p.spi_ps_input_ena);
    push_u32(out, p.spi_ps_input_addr); push_u32(out, p.spi_ps_in_control);
    push_u32(out, p.pa_cl_vs_out_cntl); push_u32(out, p.num_ps_inputs);
    for (uint32_t i = 0u; i < 32u; ++i) push_u32(out, p.spi_ps_input_cntl[i]);
    push_u32(out, p.vgt_gs_instance_cnt); push_u32(out, p.vgt_primitiveid_en);
    push_u32(out, p.ge_cntl); push_u32(out, p.ge_ngg_subgrp_cntl);
    push_u32(out, p.ge_max_output_per_subgroup); push_u32(out, p.raster_samples);
    push_u8(out, p.sample_shading); push_u8(out, p.fs_uses_point_coord);
    push_u8(out, p.vs_writes_point_size); push_u8(out, p.geom_writes_memory);
    push_u8(out, static_cast<uint8_t>(p.ps_flags));
    push_u8(out, static_cast<uint8_t>(p.ps_flags >> 8));
    push_u32_vec(out, p.mesh_code_dwords);
    push_u32_vec(out, p.fs_code_dwords);
}

struct Cursor {
    const uint8_t *p = nullptr;
    size_t len = 0u;
    size_t off = 0u;
    bool u8(uint8_t &v) {
        if (off + 1u > len) return false;
        v = p[off++];
        return true;
    }
    bool u32(uint32_t &v) {
        if (off + 4u > len) return false;
        v = get_le32(p + off);
        off += 4u;
        return true;
    }
    bool u32_vec(std::vector<uint32_t> &v, size_t max_elems = (16u * 1024u * 1024u)) {
        uint32_t n = 0u;
        if (!u32(n) || n > max_elems || off + static_cast<size_t>(n) * 4u > len) return false;
        v.resize(n);
        for (uint32_t i = 0u; i < n; ++i) {
            v[i] = get_le32(p + off);
            off += 4u;
        }
        return true;
    }
    bool samplers(std::vector<std::array<uint32_t, 4>> &s) {
        uint32_t n = 0u;
        if (!u32(n) || n > 64u || off + static_cast<size_t>(n) * 16u > len) return false;
        s.resize(n);
        for (uint32_t i = 0u; i < n; ++i) {
            for (uint32_t w = 0u; w < 4u; ++w) {
                s[i][w] = get_le32(p + off);
                off += 4u;
            }
        }
        return true;
    }
    bool mesh_pso(MeshCachePsoRegs &r) {
        if (!u32(r.gs_rsrc1) || !u32(r.gs_rsrc2) || !u32(r.gs_rsrc3) || !u32(r.gs_rsrc4) ||
            !u32(r.ps_rsrc1) || !u32(r.ps_rsrc2) || !u32(r.ps_rsrc3) || !u32(r.ps_rsrc4) ||
            !u8(r.gs_wave32) || !u8(r.ps_wave32) ||
            !u32(r.spi_gs_out_config_ps) || !u32(r.spi_shader_idx_format) ||
            !u32(r.spi_shader_pos_format) || !u32(r.spi_shader_z_format) ||
            !u32(r.spi_shader_col_format) || !u32(r.spi_ps_input_ena) ||
            !u32(r.spi_ps_input_addr) || !u32(r.spi_ps_in_control) ||
            !u32(r.pa_cl_vs_out_cntl) || !u32(r.num_ps_inputs) || r.num_ps_inputs > 32u) {
            return false;
        }
        for (uint32_t i = 0u; i < 32u; ++i) {
            if (!u32(r.spi_ps_input_cntl[i])) return false;
        }
        if (!u32(r.vgt_gs_instance_cnt) || !u32(r.vgt_primitiveid_en) ||
            !u32(r.ge_cntl) || !u32(r.ge_ngg_subgrp_cntl) ||
            !u32(r.ge_max_output_per_subgroup) || !u32(r.raster_samples) ||
            !u8(r.sample_shading) || !u8(r.fs_uses_point_coord) ||
            !u8(r.vs_writes_point_size) || !u8(r.geom_writes_memory)) {
            return false;
        }
        uint8_t lo = 0u, hi = 0u;
        if (!u8(lo) || !u8(hi)) return false;
        r.ps_flags = static_cast<uint16_t>(lo | (hi << 8));
        return u32_vec(r.mesh_code_dwords) && u32_vec(r.fs_code_dwords);
    }
};

} // namespace

std::string resolve_native_disk_cache_root(const char *env_override_dir,
                                           const char *darwin_user_cache_dir,
                                           const char *fallback_caches_dir) {
    if (is_abs_nonempty(env_override_dir)) {
        std::string dir(env_override_dir);
        while (dir.size() > 1u && dir.back() == '/') {
            dir.pop_back();
        }
        return dir;
    }
    if (is_abs_nonempty(darwin_user_cache_dir)) {
        return join_cache_subdir(darwin_user_cache_dir);
    }
    if (is_abs_nonempty(fallback_caches_dir)) {
        return join_cache_subdir(fallback_caches_dir);
    }
    return {};
}

std::string resolve_nmairpk1_pack_path(const char *env_override_path,
                                       const char *bundle_default_path) {
    if (is_abs_nonempty(env_override_path)) {
        return std::string(env_override_path);
    }
    if (is_abs_nonempty(bundle_default_path)) {
        return std::string(bundle_default_path);
    }
    return {};
}

bool pso_prewarm_cache_enabled(const char *skip_env_override) {
    const char *env =
        skip_env_override ? skip_env_override : std::getenv("GARNET_SKIP_SHADER_PREWARM");
    return !(env && env[0] == '1' && env[1] == '\0');
}

bool pso_prewarm_write_enabled(const char *write_env_override) {
    const char *env =
        write_env_override ? write_env_override : std::getenv("GARNET_PSO_PREWARM_WRITE");
    return env && env[0] == '1' && env[1] == '\0';
}

std::string resolve_pso_prewarm_dir(const char *env_override_dir,
                                    const char *default_dir) {
    const char *override_val =
        env_override_dir ? env_override_dir : std::getenv("GARNET_PSO_PREWARM_DIR");
    if (override_val && override_val[0] != '\0') {
        if (override_val[0] != '/')
            return {};
        std::string dir(override_val);
        while (dir.size() > 1u && dir.back() == '/')
            dir.pop_back();
        return dir;
    }
    if (is_abs_nonempty(default_dir)) {
        std::string dir(default_dir);
        while (dir.size() > 1u && dir.back() == '/')
            dir.pop_back();
        return dir;
    }
    return {};
}

Sha256Digest derive_render_variant_cache_key(const Sha256Digest &base_render_key,
                                             const RenderVariantFlags &flags) {
    static constexpr char kDomain[] = "GRBA-RENDER-VARIANT-V1";
    Sha256 h;
    h.update(kDomain, sizeof(kDomain) - 1u);
    h.update(base_render_key.data(), base_render_key.size());
    h.update_u32(flags.input_primitive_topology);
    const uint32_t packed =
        (flags.rasterization_enabled ? 1u : 0u) |
        (flags.dual_source_blend ? 2u : 0u) |
        (flags.fdcc_enabled ? 4u : 0u) |
        (flags.nggc_enabled ? 8u : 0u);
    h.update_u32(packed);
    h.update_u32(flags.depth_clip_mode);
    h.update_u32(flags.max_vertex_amp_count ? flags.max_vertex_amp_count : 1u);
    return h.finish();
}

Sha256Digest compute_mesh_pipeline_cache_key(const MeshPipelineCacheKeyInput &in) {
    static constexpr char kDomain[] = "GRBA-MESH-PSO-KEY-V1";
    Sha256 h;
    h.update(kDomain, sizeof(kDomain) - 1u);
    h.update_u32(in.gfx_level);
    h.update(in.compiler_info_digest.data(), in.compiler_info_digest.size());
    h.update_len_str(in.mesa_commit);
    h.update_u32(in.garnet_abi_version);
    const uint8_t has_obj = in.has_object ? 1u : 0u;
    h.update(&has_obj, 1u);
    if (in.has_object) {
        h.update_len_bytes(in.obj_bitcode, in.obj_bitcode_size);
        h.update_len_str(in.obj_entry_name);
        hash_func_constants(h, in.obj_func_constants);
    }
    h.update_len_bytes(in.mesh_bitcode, in.mesh_bitcode_size);
    h.update_len_str(in.mesh_entry_name);
    hash_func_constants(h, in.mesh_func_constants);
    const uint8_t has_fs = in.has_fs ? 1u : 0u;
    h.update(&has_fs, 1u);
    if (in.has_fs) {
        h.update_len_bytes(in.fs_bitcode, in.fs_bitcode_size);
        h.update_len_str(in.fs_entry_name);
        hash_func_constants(h, in.fs_func_constants);
    }
    h.update_u32(in.sample_count);
    const uint8_t a2c = in.alpha_to_coverage ? 1u : 0u;
    const uint8_t a2o = in.alpha_to_one ? 1u : 0u;
    h.update(&a2c, 1u);
    h.update(&a2o, 1u);
    h.update_u32(in.depth_format);
    h.update_u32(in.stencil_format);
    h.update_u32(in.payload_memory_length);
    h.update_u32(in.max_total_threads_per_object_tg);
    h.update_u32(in.max_total_threads_per_mesh_tg);
    h.update_u32(in.max_object_output_groups);
    for (const uint32_t t : in.draw_sizes) h.update_u32(t);
    for (uint32_t i = 0u; i < 8u; ++i) {
        hash_color_key(h, in.colors[i]);
    }
    return h.finish();
}

void encode_mesh_cache_payload(const MeshPipelineCachePayload &p, std::vector<uint8_t> &out) {
    out.clear();
    out.insert(out.end(), kMeshCacheMagic, kMeshCacheMagic + sizeof(kMeshCacheMagic));
    push_u32(out, kMeshCacheVersion);
    push_u8(out, p.has_object);
    push_u8(out, p.has_fragment);
    push_u8(out, p.has_pass1);
    push_u8(out, p.mesh_uses_stage_table);
    push_u8(out, p.fs_uses_stage_table);
    const uint8_t ic = std::min<uint8_t>(p.fs_inline_count, 8u);
    push_u8(out, ic);
    out.insert(out.end(), p.fs_inline_slots, p.fs_inline_slots + 8u);
    push_u8(out, p.alpha_to_coverage);
    push_u8(out, p.alpha_to_one);
    push_u8(out, p.fs_uses_discard);
    push_u8(out, p.fs_writes_depth);
    push_u8(out, p.fs_writes_stencil);
    push_u8(out, p.needs_scratch_ring);
    push_u32(out, p.sample_count);
    push_u32(out, p.topology);
    for (uint32_t i = 0u; i < 3u; ++i) push_u32(out, p.mesh_threads[i]);
    push_u32(out, p.max_output_verts);
    push_u32(out, p.max_output_prims);
    push_u32(out, p.mesh_lds_bytes);
    push_u32(out, p.max_scratch_bytes_per_wave);
    push_u32(out, p.max_threads_per_mesh_tg);
    push_u32(out, p.mesh_exec_width);
    for (uint32_t i = 0u; i < 8u; ++i) {
        const auto &b = p.blends[i];
        push_u32(out, b.pixel_format);
        push_u8(out, b.blend_enable);
        push_u8(out, b.write_mask);
        push_u32(out, b.src_rgb); push_u32(out, b.dst_rgb); push_u32(out, b.op_rgb);
        push_u32(out, b.src_alpha); push_u32(out, b.dst_alpha); push_u32(out, b.op_alpha);
    }
    push_samplers(out, p.mesh_inline_samplers);
    push_samplers(out, p.fs_inline_samplers);
    if (p.has_object) {
        push_u32(out, p.task.rsrc1); push_u32(out, p.task.rsrc2); push_u32(out, p.task.rsrc3);
        push_u32(out, p.task.scratch_bytes_per_wave);
        for (uint32_t i = 0u; i < 3u; ++i) push_u32(out, p.task.threads[i]);
        push_u8(out, p.task.wave32); push_u8(out, p.task.uses_stage_table);
        push_u32(out, p.task.payload_memory_length);
        push_u32(out, p.task.object_lds_bytes);
        push_u32(out, p.task.max_threads_per_object_tg);
        push_u32(out, p.task.object_exec_width);
        push_samplers(out, p.task.inline_samplers);
        push_u32_vec(out, p.task.code_dwords);
    }
    push_mesh_pso(out, p.pass0);
    if (p.has_pass1) {
        push_mesh_pso(out, p.pass1);
    }
}

bool decode_mesh_cache_payload(const uint8_t *data, size_t len, MeshPipelineCachePayload &out) {
    out = {};
    if (!data || len < sizeof(kMeshCacheMagic) + 4u) return false;
    if (std::memcmp(data, kMeshCacheMagic, sizeof(kMeshCacheMagic)) != 0) return false;
    Cursor c{data, len, sizeof(kMeshCacheMagic)};
    uint32_t ver = 0u;
    if (!c.u32(ver) || ver != kMeshCacheVersion) return false;
    if (!c.u8(out.has_object) || !c.u8(out.has_fragment) || !c.u8(out.has_pass1) ||
        !c.u8(out.mesh_uses_stage_table) || !c.u8(out.fs_uses_stage_table) ||
        !c.u8(out.fs_inline_count) || out.fs_inline_count > 8u) {
        return false;
    }
    if (c.off + 8u > c.len) return false;
    std::memcpy(out.fs_inline_slots, c.p + c.off, 8u);
    c.off += 8u;
    if (!c.u8(out.alpha_to_coverage) || !c.u8(out.alpha_to_one) ||
        !c.u8(out.fs_uses_discard) || !c.u8(out.fs_writes_depth) ||
        !c.u8(out.fs_writes_stencil) || !c.u8(out.needs_scratch_ring) ||
        !c.u32(out.sample_count) || !c.u32(out.topology)) {
        return false;
    }
    for (uint32_t i = 0u; i < 3u; ++i) if (!c.u32(out.mesh_threads[i])) return false;
    if (!c.u32(out.max_output_verts) || !c.u32(out.max_output_prims) ||
        !c.u32(out.mesh_lds_bytes) || !c.u32(out.max_scratch_bytes_per_wave) ||
        !c.u32(out.max_threads_per_mesh_tg) || !c.u32(out.mesh_exec_width)) {
        return false;
    }
    for (uint32_t i = 0u; i < 8u; ++i) {
        auto &b = out.blends[i];
        if (!c.u32(b.pixel_format) || !c.u8(b.blend_enable) || !c.u8(b.write_mask) ||
            !c.u32(b.src_rgb) || !c.u32(b.dst_rgb) || !c.u32(b.op_rgb) ||
            !c.u32(b.src_alpha) || !c.u32(b.dst_alpha) || !c.u32(b.op_alpha)) {
            return false;
        }
    }
    if (!c.samplers(out.mesh_inline_samplers) || !c.samplers(out.fs_inline_samplers)) {
        return false;
    }
    if (out.has_object) {
        if (!c.u32(out.task.rsrc1) || !c.u32(out.task.rsrc2) || !c.u32(out.task.rsrc3) ||
            !c.u32(out.task.scratch_bytes_per_wave)) {
            return false;
        }
        for (uint32_t i = 0u; i < 3u; ++i) if (!c.u32(out.task.threads[i])) return false;
        if (!c.u8(out.task.wave32) || !c.u8(out.task.uses_stage_table) ||
            !c.u32(out.task.payload_memory_length) || !c.u32(out.task.object_lds_bytes) ||
            !c.u32(out.task.max_threads_per_object_tg) || !c.u32(out.task.object_exec_width) ||
            !c.samplers(out.task.inline_samplers) || !c.u32_vec(out.task.code_dwords) ||
            out.task.code_dwords.empty()) {
            return false;
        }
    }
    if (!c.mesh_pso(out.pass0) || out.pass0.mesh_code_dwords.empty()) return false;
    if (out.has_fragment && out.pass0.fs_code_dwords.empty()) return false;
    if (out.has_pass1) {
        if (!c.mesh_pso(out.pass1) || out.pass1.mesh_code_dwords.empty()) return false;
        if (out.has_fragment && out.pass1.fs_code_dwords.empty()) return false;
    }
    return c.off == c.len;
}

} // namespace gm::native
