/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 */
#include "gm_native_nir_bundle.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace gm::native {

namespace {

void put_u32_le(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
}

void put_u64_le(uint8_t *p, uint64_t v) {
    put_u32_le(p, static_cast<uint32_t>(v & 0xFFFFFFFFull));
    put_u32_le(p + 4, static_cast<uint32_t>(v >> 32u));
}

uint32_t get_u32_le(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8u) |
           (static_cast<uint32_t>(p[2]) << 16u) |
           (static_cast<uint32_t>(p[3]) << 24u);
}

uint64_t get_u64_le(const uint8_t *p) {
    return static_cast<uint64_t>(get_u32_le(p)) |
           (static_cast<uint64_t>(get_u32_le(p + 4)) << 32u);
}

uint64_t align_up_8(uint64_t v) {
    return (v + 7ull) & ~7ull;
}

/* Standalone FIPS 180-4 SHA-256 (zero Mesa/Vulkan/OpenSSL dependencies). */
struct LocalSha256 {
    uint32_t st[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };
    uint64_t bitlen = 0ull;
    uint8_t  buf[64] = {};
    size_t   used = 0u;

    static uint32_t rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32u - n)); }

    void compress(const uint8_t blk[64]) {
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
            w[i] = (uint32_t(blk[i * 4]) << 24u) | (uint32_t(blk[i * 4 + 1]) << 16u) |
                   (uint32_t(blk[i * 4 + 2]) << 8u) | uint32_t(blk[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = st[0], b = st[1], c = st[2], d = st[3], e = st[4], f = st[5], g = st[6], h = st[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t t1 = h + s1 + ch + k[i] + w[i];
            uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = s0 + maj;
            h = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        st[0] += a; st[1] += b; st[2] += c; st[3] += d;
        st[4] += e; st[5] += f; st[6] += g; st[7] += h;
    }

    void update(const void *data, size_t len) {
        const auto *p = static_cast<const uint8_t *>(data);
        while (len > 0u) {
            size_t take = 64u - used;
            if (take > len) take = len;
            std::memcpy(buf + used, p, take);
            used += take;
            p += take;
            len -= take;
            if (used == 64u) {
                compress(buf);
                bitlen += 512ull;
                used = 0u;
            }
        }
    }

    Gmnirb1Sha256 finish() {
        const uint64_t total_bits = bitlen + static_cast<uint64_t>(used) * 8ull;
        buf[used++] = 0x80u;
        if (used > 56u) {
            std::memset(buf + used, 0, 64u - used);
            compress(buf);
            used = 0u;
        }
        std::memset(buf + used, 0, 56u - used);
        for (int i = 0; i < 8; ++i)
            buf[56 + i] = static_cast<uint8_t>((total_bits >> ((7 - i) * 8)) & 0xFFu);
        compress(buf);
        Gmnirb1Sha256 out{};
        for (size_t i = 0; i < 8; ++i) {
            out[i * 4 + 0] = static_cast<uint8_t>((st[i] >> 24u) & 0xFFu);
            out[i * 4 + 1] = static_cast<uint8_t>((st[i] >> 16u) & 0xFFu);
            out[i * 4 + 2] = static_cast<uint8_t>((st[i] >> 8u) & 0xFFu);
            out[i * 4 + 3] = static_cast<uint8_t>(st[i] & 0xFFu);
        }
        return out;
    }

    static Gmnirb1Sha256 hash_bytes(const void *data, size_t len) {
        LocalSha256 h;
        h.update(data, len);
        return h.finish();
    }
};

} // namespace

const char *gmnirb1_status_name(Gmnirb1Status status) {
    switch (status) {
    case Gmnirb1Status::Ok: return "Ok";
    case Gmnirb1Status::InvalidArg: return "InvalidArg";
    case Gmnirb1Status::DuplicateEntry: return "DuplicateEntry";
    case Gmnirb1Status::NotFound: return "NotFound";
    case Gmnirb1Status::SymlinkRefused: return "SymlinkRefused";
    case Gmnirb1Status::IoError: return "IoError";
    case Gmnirb1Status::CorruptHeader: return "CorruptHeader";
    case Gmnirb1Status::UnsupportedVersion: return "UnsupportedVersion";
    case Gmnirb1Status::TruncatedOrOverflow: return "TruncatedOrOverflow";
    case Gmnirb1Status::CorruptHash: return "CorruptHash";
    case Gmnirb1Status::AbiMismatch: return "AbiMismatch";
    case Gmnirb1Status::ForbiddenSpirvMagic: return "ForbiddenSpirvMagic";
    }
    return "Unknown";
}

bool gmnirb1_contains_spirv_magic(const uint8_t *bytes, size_t len) {
    if (!bytes || len < 4u)
        return false;
    /* Volatile XOR mask prevents compiler constant folding from embedding raw SPIR-V magic in .text/.rodata. */
    const volatile uint32_t mask_v = 0x5A5A5A5Au;
    const uint32_t mask = mask_v;
    const uint32_t target_le = 0x5D795859u; /* 0x07230203 ^ 0x5A5A5A5A */
    const uint32_t target_be = 0x5958795Du; /* 0x03022307 ^ 0x5A5A5A5A */
    for (size_t i = 0; i + 4u <= len; ++i) {
        uint32_t w = 0u;
        std::memcpy(&w, bytes + i, 4u);
        const uint32_t x = w ^ mask;
        if (x == target_le || x == target_be)
            return true;
    }
    return false;
}

std::string gmnirb1_normalize_mesa_commit(const std::string &mesa_commit) {
    size_t b = 0u;
    size_t e = mesa_commit.size();
    auto is_ws = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (b < e && is_ws(mesa_commit[b]))
        ++b;
    while (e > b && is_ws(mesa_commit[e - 1u]))
        --e;
    if (b == e)
        return {};

    std::string trimmed = mesa_commit.substr(b, e - b);
    bool all_hex = (trimmed.size() >= 12u);
    for (char &c : trimmed) {
        if (c >= 'A' && c <= 'F')
            c = static_cast<char>(c - 'A' + 'a');
        const bool is_hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!is_hex)
            all_hex = false;
    }
    if (all_hex && trimmed.size() > 12u)
        trimmed.resize(12u);
    return trimmed;
}

uint64_t gmnirb1_compute_wire_abi_hash(const std::string &mesa_commit,
                                       uint32_t nir_wire_version,
                                       uint32_t stage_table_abi_version) {
    const std::string norm = gmnirb1_normalize_mesa_commit(mesa_commit);
    if (norm.empty() || norm.size() >= kGmnirb1MesaCommitMaxBytes)
        return 0u;

    auto is_little_endian = []() -> uint32_t {
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
        return 1u;
#elif defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
        return 2u;
#else
        const uint16_t probe = 0x0102u;
        uint8_t first = 0u;
        std::memcpy(&first, &probe, 1u);
        return (first == 0x02u) ? 1u : 2u;
#endif
    };

    LocalSha256 h;
    static constexpr char kDomainTag[] = "GMNIRB1-WIRE-ABI-v1\n";
    h.update(kDomainTag, sizeof(kDomainTag) - 1u);

    auto hash_u32 = [&h](uint32_t v) {
        uint8_t le[4];
        put_u32_le(le, v);
        h.update(le, sizeof(le));
    };

    hash_u32(kGmnirb1FormatVersion);
    hash_u32(nir_wire_version);
    hash_u32(stage_table_abi_version);
    hash_u32(kGmnirb1Gfx12StageTableBytes);
    hash_u32(kGmnirb1Gfx12GridSizeOffset);
    hash_u32(kGmnirb1Gfx12Tier2CountOffset);
    hash_u32(kGmnirb1Gfx12NumWorkgroupsOffset);
    hash_u32(kGmnirb1Gfx12LocalSizeOffset);
    hash_u32(kGmnirb1Gfx12MaxUserSgprs);
    hash_u32(kGmnirb1Gfx12MaxInlineBuffers);
    hash_u32(is_little_endian());
    hash_u32(static_cast<uint32_t>(sizeof(void *)));
    hash_u32(static_cast<uint32_t>(norm.size()));
    h.update(norm.data(), norm.size());

    const Gmnirb1Sha256 digest = h.finish();
    uint64_t out = 0u;
    for (size_t i = 0u; i < 8u; ++i)
        out = (out << 8u) | static_cast<uint64_t>(digest[i]);
    /* Reserve 0 as the invalid/unset sentinel. */
    return (out == 0u) ? 1u : out;
}

Gmnirb1Builder::Gmnirb1Builder(uint64_t mesa_abi_hash, const std::string &mesa_commit)
    : mesa_abi_hash_(mesa_abi_hash), mesa_commit_(gmnirb1_normalize_mesa_commit(mesa_commit)) {}

Gmnirb1Status Gmnirb1Builder::add_entry(const Gmnirb1EntryInput &entry) {
    if (entry.name.empty() || entry.name.size() >= kGmnirb1NameMaxBytes)
        return Gmnirb1Status::InvalidArg;
    if (entry.nir_bytes.empty())
        return Gmnirb1Status::InvalidArg;
    if (entries_.size() >= kGmnirb1MaxEntries)
        return Gmnirb1Status::InvalidArg;
    if (index_by_name_.find(entry.name) != index_by_name_.end())
        return Gmnirb1Status::DuplicateEntry;
    if (gmnirb1_contains_spirv_magic(entry.nir_bytes.data(), entry.nir_bytes.size()))
        return Gmnirb1Status::ForbiddenSpirvMagic;

    index_by_name_[entry.name] = entries_.size();
    entries_.push_back(entry);
    return Gmnirb1Status::Ok;
}

Gmnirb1Status Gmnirb1Builder::finalize(std::vector<uint8_t> &out_bytes) const {
    if (mesa_abi_hash_ == 0u)
        return Gmnirb1Status::InvalidArg;
    if (mesa_commit_.size() >= kGmnirb1MesaCommitMaxBytes)
        return Gmnirb1Status::InvalidArg;

    const uint64_t toc_offset = kGmnirb1HeaderBytes;
    const uint64_t toc_bytes = static_cast<uint64_t>(entries_.size()) * kGmnirb1TocEntryBytes;
    const uint64_t payload_offset = align_up_8(toc_offset + toc_bytes);

    uint64_t cursor = payload_offset;
    std::vector<uint64_t> offsets(entries_.size(), 0u);
    for (size_t i = 0; i < entries_.size(); ++i) {
        offsets[i] = cursor;
        const uint64_t sz = entries_[i].nir_bytes.size();
        if (sz > kGmnirb1MaxBundleBytes || cursor > kGmnirb1MaxBundleBytes - sz)
            return Gmnirb1Status::TruncatedOrOverflow;
        cursor = align_up_8(cursor + sz);
    }
    if (cursor > kGmnirb1MaxBundleBytes)
        return Gmnirb1Status::TruncatedOrOverflow;

    out_bytes.assign(static_cast<size_t>(cursor), 0u);
    uint8_t *hdr = out_bytes.data();

    /* Header layout (128 bytes):
     *   [0..7]    magic ("GMNIRB1\0")
     *   [8..11]   format_version (1)
     *   [12..15]  header_size (128)
     *   [16..23]  mesa_abi_hash
     *   [24..27]  entry_count
     *   [28..31]  reserved (0)
     *   [32..39]  toc_offset
     *   [40..47]  payload_offset
     *   [48..55]  total_bytes
     *   [56..87]  file_sha256 (computed with [56..87] zeroed)
     *   [88..127] mesa_commit ASCII (40B max, NUL-terminated)
     */
    std::memcpy(hdr + 0, kGmnirb1Magic, 8u);
    put_u32_le(hdr + 8, kGmnirb1FormatVersion);
    put_u32_le(hdr + 12, kGmnirb1HeaderBytes);
    put_u64_le(hdr + 16, mesa_abi_hash_);
    put_u32_le(hdr + 24, static_cast<uint32_t>(entries_.size()));
    put_u32_le(hdr + 28, 0u);
    put_u64_le(hdr + 32, toc_offset);
    put_u64_le(hdr + 40, payload_offset);
    put_u64_le(hdr + 48, cursor);
    if (!mesa_commit_.empty()) {
        const size_t clen = std::min<size_t>(mesa_commit_.size(), 39u);
        std::memcpy(hdr + 88, mesa_commit_.data(), clen);
    }

    for (size_t i = 0; i < entries_.size(); ++i) {
        const auto &e = entries_[i];
        uint8_t *toc = out_bytes.data() + toc_offset + i * kGmnirb1TocEntryBytes;
        /* TOC Entry layout (128 bytes):
         *   [0..47]   name (48B NUL-terminated ASCII, max 47 chars)
         *   [48..51]  kind
         *   [52..55]  flags
         *   [56..63]  variant_key
         *   [64..67]  wg_x
         *   [68..71]  wg_y
         *   [72..75]  wg_z
         *   [76..79]  num_ssbos
         *   [80..87]  nir_offset
         *   [88..95]  nir_size
         *   [96..127] nir_sha256 (full 32B FIPS 180-4 SHA-256) */
        if (e.name.size() >= kGmnirb1NameMaxBytes)
            return Gmnirb1Status::InvalidArg;
        std::memcpy(toc + 0, e.name.data(), e.name.size());
        put_u32_le(toc + 48, static_cast<uint32_t>(e.kind));
        put_u32_le(toc + 52, e.flags);
        put_u64_le(toc + 56, e.variant_key);
        put_u32_le(toc + 64, e.workgroup_size[0]);
        put_u32_le(toc + 68, e.workgroup_size[1]);
        put_u32_le(toc + 72, e.workgroup_size[2]);
        put_u32_le(toc + 76, e.num_ssbos);
        put_u64_le(toc + 80, offsets[i]);
        put_u64_le(toc + 88, e.nir_bytes.size());

        Gmnirb1Sha256 ph = LocalSha256::hash_bytes(e.nir_bytes.data(), e.nir_bytes.size());
        std::memcpy(toc + 96, ph.data(), 32u);
        std::memcpy(out_bytes.data() + offsets[i], e.nir_bytes.data(), e.nir_bytes.size());
    }

    Gmnirb1Sha256 file_hash = LocalSha256::hash_bytes(out_bytes.data(), out_bytes.size());
    std::memcpy(hdr + 56, file_hash.data(), 32u);
    return Gmnirb1Status::Ok;
}

Gmnirb1Status Gmnirb1Bundle::load_from_bytes(std::vector<uint8_t> bytes,
                                             uint64_t expected_mesa_abi_hash) {
    loaded_ = false;
    mesa_abi_hash_ = 0u;
    mesa_commit_.clear();
    backing_.clear();
    entries_.clear();
    index_by_name_.clear();

    if (bytes.size() < kGmnirb1HeaderBytes || bytes.size() > kGmnirb1MaxBundleBytes)
        return Gmnirb1Status::TruncatedOrOverflow;

    const uint8_t *hdr = bytes.data();
    if (std::memcmp(hdr, kGmnirb1Magic, 8u) != 0)
        return Gmnirb1Status::CorruptHeader;

    const uint32_t ver = get_u32_le(hdr + 8);
    if (ver != kGmnirb1FormatVersion)
        return Gmnirb1Status::UnsupportedVersion;

    const uint32_t hdr_sz = get_u32_le(hdr + 12);
    if (hdr_sz != kGmnirb1HeaderBytes)
        return Gmnirb1Status::CorruptHeader;

    const uint64_t abi_hash = get_u64_le(hdr + 16);
    const uint32_t entry_count = get_u32_le(hdr + 24);
    const uint64_t toc_offset = get_u64_le(hdr + 32);
    const uint64_t payload_offset = get_u64_le(hdr + 40);
    const uint64_t total_bytes = get_u64_le(hdr + 48);

    if (entry_count > kGmnirb1MaxEntries)
        return Gmnirb1Status::CorruptHeader;
    if (total_bytes != bytes.size())
        return Gmnirb1Status::TruncatedOrOverflow;
    if (toc_offset != kGmnirb1HeaderBytes)
        return Gmnirb1Status::CorruptHeader;

    const uint64_t toc_bytes = static_cast<uint64_t>(entry_count) * kGmnirb1TocEntryBytes;
    if (toc_bytes > total_bytes - toc_offset || payload_offset < toc_offset + toc_bytes ||
        payload_offset > total_bytes) {
        return Gmnirb1Status::TruncatedOrOverflow;
    }

    if (abi_hash == 0u)
        return Gmnirb1Status::AbiMismatch;

    /* Verify full-file SHA-256 (with header [56..87] treated as zero). */
    Gmnirb1Sha256 stored_hash = {};
    std::memcpy(stored_hash.data(), hdr + 56, 32u);
    LocalSha256 hasher;
    hasher.update(bytes.data(), 56u);
    static constexpr uint8_t kZeros32[32] = {};
    hasher.update(kZeros32, 32u);
    hasher.update(bytes.data() + 88u, bytes.size() - 88u);
    Gmnirb1Sha256 computed_hash = hasher.finish();
    if (computed_hash != stored_hash)
        return Gmnirb1Status::CorruptHash;

    /* Verify commit string NUL termination */
    size_t clen = 0u;
    while (clen < 40u && hdr[88u + clen] != 0u)
        ++clen;
    std::string commit_str(reinterpret_cast<const char *>(hdr + 88u), clen);

    /* Always verify the stored hash against the commit-derived wire ABI hash.
     * Production loaders pass expected=0, so trusting the stored value alone
     * would accept stale bundles baked under an older Stage Table ABI. */
    const uint64_t derived_hash = gmnirb1_compute_wire_abi_hash(commit_str);
    if (derived_hash == 0u || abi_hash != derived_hash)
        return Gmnirb1Status::AbiMismatch;
    if (expected_mesa_abi_hash != 0u && abi_hash != expected_mesa_abi_hash)
        return Gmnirb1Status::AbiMismatch;

    std::vector<Gmnirb1EntryView> parsed;
    parsed.reserve(entry_count);
    std::unordered_map<std::string, size_t> idx_map;
    idx_map.reserve(entry_count);

    for (uint32_t i = 0; i < entry_count; ++i) {
        const uint8_t *toc = bytes.data() + toc_offset + static_cast<size_t>(i) * kGmnirb1TocEntryBytes;
        size_t nlen = 0u;
        while (nlen < 48u && toc[nlen] != 0u)
            ++nlen;
        if (nlen == 0u || nlen == 48u)
            return Gmnirb1Status::CorruptHeader;

        Gmnirb1EntryView v;
        v.name.assign(reinterpret_cast<const char *>(toc), nlen);
        if (idx_map.find(v.name) != idx_map.end())
            return Gmnirb1Status::DuplicateEntry;

        v.kind = static_cast<Gmnirb1ShaderKind>(get_u32_le(toc + 48));
        v.flags = get_u32_le(toc + 52);
        v.variant_key = get_u64_le(toc + 56);
        v.workgroup_size[0] = get_u32_le(toc + 64);
        v.workgroup_size[1] = get_u32_le(toc + 68);
        v.workgroup_size[2] = get_u32_le(toc + 72);
        v.num_ssbos = get_u32_le(toc + 76);

        const uint64_t off = get_u64_le(toc + 80);
        const uint64_t sz = get_u64_le(toc + 88);
        if (sz == 0u || off < payload_offset || off > total_bytes || sz > total_bytes - off)
            return Gmnirb1Status::TruncatedOrOverflow;

        std::memcpy(v.nir_sha256.data(), toc + 96, 32u);
        const uint8_t *pdata = bytes.data() + off;
        if (gmnirb1_contains_spirv_magic(pdata, static_cast<size_t>(sz)))
            return Gmnirb1Status::ForbiddenSpirvMagic;

        Gmnirb1Sha256 actual_ph = LocalSha256::hash_bytes(pdata, static_cast<size_t>(sz));
        if (actual_ph != v.nir_sha256)
            return Gmnirb1Status::CorruptHash;

        v.nir_size = static_cast<size_t>(sz);
        idx_map[v.name] = parsed.size();
        parsed.push_back(std::move(v));
    }

    backing_ = std::move(bytes);
    for (uint32_t i = 0; i < entry_count; ++i) {
        const uint8_t *toc = backing_.data() + toc_offset + static_cast<size_t>(i) * kGmnirb1TocEntryBytes;
        parsed[i].nir_data = backing_.data() + get_u64_le(toc + 80);
    }
    mesa_abi_hash_ = abi_hash;
    mesa_commit_ = std::move(commit_str);
    entries_ = std::move(parsed);
    index_by_name_ = std::move(idx_map);
    loaded_ = true;
    return Gmnirb1Status::Ok;
}

Gmnirb1Status Gmnirb1Bundle::load_from_file(const std::string &path,
                                            uint64_t expected_mesa_abi_hash) {
    if (path.empty())
        return Gmnirb1Status::InvalidArg;

    int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW);
    if (fd < 0) {
        if (errno == ELOOP)
            return Gmnirb1Status::SymlinkRefused;
        return Gmnirb1Status::IoError;
    }

    struct stat st = {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return Gmnirb1Status::IoError;
    }
    if (st.st_size < static_cast<off_t>(kGmnirb1HeaderBytes) ||
        static_cast<uint64_t>(st.st_size) > kGmnirb1MaxBundleBytes) {
        ::close(fd);
        return Gmnirb1Status::TruncatedOrOverflow;
    }

    std::vector<uint8_t> buf(static_cast<size_t>(st.st_size));
    size_t got = 0u;
    while (got < buf.size()) {
        ssize_t n = ::read(fd, buf.data() + got, buf.size() - got);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            ::close(fd);
            return Gmnirb1Status::IoError;
        }
        if (n == 0)
            break;
        got += static_cast<size_t>(n);
    }
    ::close(fd);
    if (got != buf.size())
        return Gmnirb1Status::TruncatedOrOverflow;

    return load_from_bytes(std::move(buf), expected_mesa_abi_hash);
}

Gmnirb1Status Gmnirb1Bundle::probe_file_header(const std::string &path,
                                               uint64_t expected_mesa_abi_hash) {
    if (path.empty())
        return Gmnirb1Status::InvalidArg;

    int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW);
    if (fd < 0) {
        if (errno == ELOOP)
            return Gmnirb1Status::SymlinkRefused;
        return Gmnirb1Status::IoError;
    }

    struct stat st = {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return Gmnirb1Status::IoError;
    }
    if (st.st_size < static_cast<off_t>(kGmnirb1HeaderBytes) ||
        static_cast<uint64_t>(st.st_size) > kGmnirb1MaxBundleBytes) {
        ::close(fd);
        return Gmnirb1Status::TruncatedOrOverflow;
    }

    uint8_t hdr[kGmnirb1HeaderBytes] = {};
    size_t got = 0u;
    while (got < sizeof(hdr)) {
        ssize_t n = ::read(fd, hdr + got, sizeof(hdr) - got);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            ::close(fd);
            return Gmnirb1Status::IoError;
        }
        if (n == 0)
            break;
        got += static_cast<size_t>(n);
    }
    ::close(fd);
    if (got != sizeof(hdr))
        return Gmnirb1Status::TruncatedOrOverflow;

    if (std::memcmp(hdr, kGmnirb1Magic, 8u) != 0)
        return Gmnirb1Status::CorruptHeader;
    if (get_u32_le(hdr + 8) != kGmnirb1FormatVersion)
        return Gmnirb1Status::UnsupportedVersion;
    if (get_u32_le(hdr + 12) != kGmnirb1HeaderBytes)
        return Gmnirb1Status::CorruptHeader;

    const uint64_t abi_hash = get_u64_le(hdr + 16);
    const uint32_t entry_count = get_u32_le(hdr + 24);
    const uint64_t toc_offset = get_u64_le(hdr + 32);
    const uint64_t payload_offset = get_u64_le(hdr + 40);
    const uint64_t total_bytes = get_u64_le(hdr + 48);

    if (entry_count == 0u || entry_count > kGmnirb1MaxEntries || toc_offset != kGmnirb1HeaderBytes)
        return Gmnirb1Status::CorruptHeader;
    if (total_bytes != static_cast<uint64_t>(st.st_size))
        return Gmnirb1Status::TruncatedOrOverflow;
    const uint64_t toc_bytes = static_cast<uint64_t>(entry_count) * kGmnirb1TocEntryBytes;
    if (toc_bytes > total_bytes - toc_offset || payload_offset < toc_offset + toc_bytes ||
        payload_offset > total_bytes) {
        return Gmnirb1Status::TruncatedOrOverflow;
    }
    if (abi_hash == 0u || (expected_mesa_abi_hash != 0u && abi_hash != expected_mesa_abi_hash))
        return Gmnirb1Status::AbiMismatch;
    return Gmnirb1Status::Ok;
}

const Gmnirb1EntryView *Gmnirb1Bundle::find(const std::string &name) const {
    auto it = index_by_name_.find(name);
    if (it == index_by_name_.end())
        return nullptr;
    return &entries_[it->second];
}

} // namespace gm::native
