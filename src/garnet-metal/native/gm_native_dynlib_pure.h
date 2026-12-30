/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_dynlib_pure.h - Pure C++17 '.grdl' dynamic library container codec,
 * safe O_NOFOLLOW file I/O (zero mmap), cross-library symbol resolver, and
 * default-ON capability gate (kill-switch GARNET_NATIVE_DYNLIB=0) for pure-native MTLDynamicLibrary.
 *
 * Wire format matches garnet_dynlib_vft.h ('GRDL' v1, ABI 1, 64B header,
 * whole-file and payload CRC32). Zero Objective-C / zero Vulkan / zero SPIR-V.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_DYNLIB_PURE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_DYNLIB_PURE_H

#include "gm_native_ws_policy.h"
#include "garnet_crc.h"

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace gm::native::dynlib {

inline constexpr char kGrdlMagic[4] = {'G', 'R', 'D', 'L'};
inline constexpr uint32_t kGrdlFormatVersion = 1u;
inline constexpr uint32_t kGrdlAbiVersion = 1u;
inline constexpr uint32_t kGrdlHeaderBytes = 64u;
inline constexpr uint32_t kGrdlFileCrcOffset = 60u;
inline constexpr uint32_t kGrdlMaxInstallName = 4096u;
inline constexpr uint32_t kGrdlMaxSymbols = 4096u;
inline constexpr uint32_t kGrdlMaxSymbolLen = 4096u;
inline constexpr uint32_t kGrdlMaxModules = 256u;
inline constexpr uint64_t kGrdlMaxModuleBytes = (32ull << 20);
inline constexpr uint64_t kGrdlMaxFileBytes = (64ull << 20);

enum DynlibPayloadKind : uint32_t {
    kPayloadAirBitcode = 1u,
    kPayloadLlvmIr = 2u,
    kPayloadMetallib = 3u,
};

enum class DynlibStatus : uint32_t {
    Ok = 0,
    InvalidArgument,
    Truncated,
    BadMagic,
    BadVersion,
    AbiMismatch,
    BadHeader,
    BadFileCrc,
    BadPayloadCrc,
    OutOfBounds,
    DuplicateSymbol,
    EmptySymbols,
    UnsupportedPayload,
    ContainsSpirv,
    MissingSymbol,
    AmbiguousSymbol,
    IoError,
};

struct DynlibModule {
    uint32_t kind = kPayloadAirBitcode;
    std::vector<uint8_t> data;
};

struct DynlibContainer {
    std::string install_name;
    std::vector<std::string> symbols;
    std::vector<DynlibModule> modules;
};

struct ResolvedDynlibSymbol {
    std::string symbol;
    size_t library_index = 0u;
    size_t module_index = 0u;
};

/* Default-ON with =0 kill-switch (WindowServer always false). */
inline bool native_dynlib_enabled(const char *env_val) {
    return !(env_val && env_val[0] == '0' && env_val[1] == '\0');
}

/* Forced false in WindowServer; default-ON with GARNET_NATIVE_DYNLIB=0 kill-switch. */
inline bool native_dynlib_ready(bool is_window_server, const char *env_val) {
    if (ws_refuses(is_window_server, WsFeature::DynamicLibraries)) {
        return false;
    }
    return native_dynlib_enabled(env_val);
}

inline bool validate_install_name(const std::string &name, std::string &out_error) {
    if (name.empty() || name.size() > kGrdlMaxInstallName) {
        out_error = "installName must be non-empty and <= 4096 bytes";
        return false;
    }
    if (name.find('\0') != std::string::npos) {
        out_error = "installName must not contain NUL bytes";
        return false;
    }
    return true;
}

inline bool contains_spirv_magic_masked(const uint8_t *data, size_t len) {
    if (!data || len < 4u) {
        return false;
    }
    const volatile uint32_t mask_v = 0x5A5A5A5Au;
    const uint32_t spv_le = 0x5D795859u ^ mask_v;
    const uint32_t spv_be = 0x5958795Du ^ mask_v;
    for (size_t i = 0u; i + 4u <= len; i += 4u) {
        uint32_t w = 0u;
        std::memcpy(&w, data + i, sizeof(w));
        if (w == spv_le || w == spv_be) {
            return true;
        }
    }
    return false;
}

namespace detail {

inline uint32_t get_u32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8u) |
           (static_cast<uint32_t>(p[2]) << 16u) |
           (static_cast<uint32_t>(p[3]) << 24u);
}

inline uint64_t get_u64(const uint8_t *p) {
    return static_cast<uint64_t>(get_u32(p)) |
           (static_cast<uint64_t>(get_u32(p + 4u)) << 32u);
}

inline void put_u32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
}

inline void put_u64(uint8_t *p, uint64_t v) {
    put_u32(p, static_cast<uint32_t>(v & 0xFFFFFFFFull));
    put_u32(p + 4u, static_cast<uint32_t>(v >> 32u));
}

inline bool payload_kind_supported(uint32_t kind) {
    return kind == kPayloadAirBitcode || kind == kPayloadMetallib;
}

inline uint32_t compute_file_crc(const uint8_t *buf, size_t len) {
    uint32_t crc = rdna4crc32(0u, buf, kGrdlFileCrcOffset);
    if (len > kGrdlHeaderBytes) {
        crc = rdna4crc32(crc, buf + kGrdlHeaderBytes, len - kGrdlHeaderBytes);
    }
    return crc;
}

} // namespace detail

inline DynlibStatus serialize_dynlib_grdl(const DynlibContainer &c,
                                          std::vector<uint8_t> &out_bytes,
                                          std::string &out_error) {
    out_bytes.clear();
    if (!validate_install_name(c.install_name, out_error)) {
        return DynlibStatus::InvalidArgument;
    }
    if (c.symbols.empty()) {
        out_error = "dynamic library must export at least one symbol";
        return DynlibStatus::EmptySymbols;
    }
    if (c.symbols.size() > kGrdlMaxSymbols || c.modules.empty() ||
        c.modules.size() > kGrdlMaxModules) {
        out_error = "dynamic library symbol or module count out of bounds";
        return DynlibStatus::OutOfBounds;
    }

    uint64_t total = kGrdlHeaderBytes + static_cast<uint64_t>(c.install_name.size());
    std::unordered_set<std::string> seen;
    seen.reserve(c.symbols.size());
    for (const auto &sym : c.symbols) {
        if (sym.empty() || sym.size() > kGrdlMaxSymbolLen || sym.find('\0') != std::string::npos) {
            out_error = "invalid exported symbol name";
            return DynlibStatus::InvalidArgument;
        }
        if (!seen.insert(sym).second) {
            out_error = "duplicate exported symbol: " + sym;
            return DynlibStatus::DuplicateSymbol;
        }
        const uint64_t add = 4ull + static_cast<uint64_t>(sym.size());
        if (add > kGrdlMaxFileBytes - total) {
            out_error = "dynamic library exceeds maximum file size";
            return DynlibStatus::OutOfBounds;
        }
        total += add;
    }

    uint64_t payload_bytes = 0ull;
    uint32_t payload_crc = 0u;
    for (const auto &m : c.modules) {
        if (!detail::payload_kind_supported(m.kind)) {
            out_error = "unsupported dynamic library payload kind";
            return DynlibStatus::UnsupportedPayload;
        }
        if (m.data.empty() || static_cast<uint64_t>(m.data.size()) > kGrdlMaxModuleBytes) {
            out_error = "dynamic library module size out of bounds";
            return DynlibStatus::OutOfBounds;
        }
        if (contains_spirv_magic_masked(m.data.data(), m.data.size())) {
            out_error = "SPIR-V payload is forbidden in pure-native GRDL";
            return DynlibStatus::ContainsSpirv;
        }
        const uint64_t add = 8ull + static_cast<uint64_t>(m.data.size());
        if (add > kGrdlMaxFileBytes - total) {
            out_error = "dynamic library exceeds maximum file size";
            return DynlibStatus::OutOfBounds;
        }
        total += add;
        payload_bytes += static_cast<uint64_t>(m.data.size());
        payload_crc = rdna4crc32(payload_crc, m.data.data(), m.data.size());
    }

    out_bytes.resize(static_cast<size_t>(total), 0u);
    size_t cursor = kGrdlHeaderBytes;
    std::memcpy(out_bytes.data() + cursor, c.install_name.data(), c.install_name.size());
    cursor += c.install_name.size();

    for (const auto &sym : c.symbols) {
        detail::put_u32(out_bytes.data() + cursor, static_cast<uint32_t>(sym.size()));
        cursor += 4u;
        std::memcpy(out_bytes.data() + cursor, sym.data(), sym.size());
        cursor += sym.size();
    }

    for (const auto &m : c.modules) {
        detail::put_u32(out_bytes.data() + cursor, m.kind);
        detail::put_u32(out_bytes.data() + cursor + 4u, static_cast<uint32_t>(m.data.size()));
        cursor += 8u;
        std::memcpy(out_bytes.data() + cursor, m.data.data(), m.data.size());
        cursor += m.data.size();
    }

    uint8_t *hdr = out_bytes.data();
    std::memcpy(hdr + 0u, kGrdlMagic, 4u);
    detail::put_u32(hdr + 4u, kGrdlFormatVersion);
    detail::put_u32(hdr + 8u, kGrdlHeaderBytes);
    detail::put_u32(hdr + 12u, kGrdlAbiVersion);
    detail::put_u32(hdr + 16u, c.modules[0].kind);
    detail::put_u32(hdr + 20u, 0u);
    detail::put_u32(hdr + 24u, static_cast<uint32_t>(c.install_name.size()));
    detail::put_u32(hdr + 28u, static_cast<uint32_t>(c.symbols.size()));
    detail::put_u32(hdr + 32u, static_cast<uint32_t>(c.modules.size()));
    detail::put_u32(hdr + 36u, 0u);
    detail::put_u64(hdr + 40u, total);
    detail::put_u64(hdr + 48u, payload_bytes);
    detail::put_u32(hdr + 56u, payload_crc);
    detail::put_u32(hdr + kGrdlFileCrcOffset, 0u);
    const uint32_t file_crc = detail::compute_file_crc(out_bytes.data(), out_bytes.size());
    detail::put_u32(hdr + kGrdlFileCrcOffset, file_crc);
    return DynlibStatus::Ok;
}

inline DynlibStatus deserialize_dynlib_grdl(const uint8_t *raw,
                                            size_t len,
                                            DynlibContainer &out,
                                            std::string &out_error) {
    out = {};
    if (!raw) {
        out_error = "null GRDL input buffer";
        return DynlibStatus::InvalidArgument;
    }
    if (len < kGrdlHeaderBytes) {
        out_error = "truncated GRDL header";
        return DynlibStatus::Truncated;
    }
    if (static_cast<uint64_t>(len) > kGrdlMaxFileBytes) {
        out_error = "GRDL exceeds maximum file size";
        return DynlibStatus::OutOfBounds;
    }
    if (std::memcmp(raw, kGrdlMagic, 4u) != 0) {
        out_error = "bad GRDL magic";
        return DynlibStatus::BadMagic;
    }

    const uint32_t format_ver = detail::get_u32(raw + 4u);
    const uint32_t header_size = detail::get_u32(raw + 8u);
    const uint32_t abi_ver = detail::get_u32(raw + 12u);
    const uint32_t payload_kind = detail::get_u32(raw + 16u);
    const uint32_t flags = detail::get_u32(raw + 20u);
    const uint32_t iname_len = detail::get_u32(raw + 24u);
    const uint32_t sym_count = detail::get_u32(raw + 28u);
    const uint32_t mod_count = detail::get_u32(raw + 32u);
    const uint32_t reserved = detail::get_u32(raw + 36u);
    const uint64_t total_size = detail::get_u64(raw + 40u);
    const uint64_t declared_payload = detail::get_u64(raw + 48u);
    const uint32_t declared_payload_crc = detail::get_u32(raw + 56u);
    const uint32_t declared_file_crc = detail::get_u32(raw + kGrdlFileCrcOffset);

    if (format_ver != kGrdlFormatVersion) {
        out_error = "unsupported GRDL format version";
        return DynlibStatus::BadVersion;
    }
    if (abi_ver != kGrdlAbiVersion) {
        out_error = "GRDL ABI version mismatch";
        return DynlibStatus::AbiMismatch;
    }
    if (header_size != kGrdlHeaderBytes || flags != 0u || reserved != 0u) {
        out_error = "malformed GRDL header";
        return DynlibStatus::BadHeader;
    }
    if (!detail::payload_kind_supported(payload_kind)) {
        out_error = "unsupported GRDL payload kind";
        return DynlibStatus::UnsupportedPayload;
    }
    if (total_size != static_cast<uint64_t>(len)) {
        out_error = "GRDL total_size mismatch";
        return static_cast<uint64_t>(len) < total_size
                   ? DynlibStatus::Truncated
                   : DynlibStatus::OutOfBounds;
    }
    if (iname_len == 0u || iname_len > kGrdlMaxInstallName ||
        sym_count > kGrdlMaxSymbols || mod_count == 0u || mod_count > kGrdlMaxModules) {
        out_error = "GRDL counts out of bounds";
        return DynlibStatus::OutOfBounds;
    }
    if (sym_count == 0u) {
        out_error = "GRDL exported symbol table is empty";
        return DynlibStatus::EmptySymbols;
    }
    if (detail::compute_file_crc(raw, len) != declared_file_crc) {
        out_error = "GRDL whole-file CRC32 mismatch";
        return DynlibStatus::BadFileCrc;
    }

    size_t cursor = kGrdlHeaderBytes;
    if (iname_len > len - cursor) {
        out_error = "truncated GRDL installName";
        return DynlibStatus::Truncated;
    }
    DynlibContainer tmp;
    tmp.install_name.assign(reinterpret_cast<const char *>(raw + cursor), iname_len);
    if (!validate_install_name(tmp.install_name, out_error)) {
        return DynlibStatus::BadHeader;
    }
    cursor += iname_len;

    std::unordered_set<std::string> seen;
    seen.reserve(sym_count);
    tmp.symbols.reserve(sym_count);
    for (uint32_t i = 0u; i < sym_count; ++i) {
        if (4u > len - cursor) {
            out_error = "truncated GRDL symbol length";
            return DynlibStatus::Truncated;
        }
        const uint32_t slen = detail::get_u32(raw + cursor);
        cursor += 4u;
        if (slen == 0u || slen > kGrdlMaxSymbolLen) {
            out_error = "GRDL symbol length out of bounds";
            return DynlibStatus::OutOfBounds;
        }
        if (slen > len - cursor) {
            out_error = "truncated GRDL symbol bytes";
            return DynlibStatus::Truncated;
        }
        std::string sym(reinterpret_cast<const char *>(raw + cursor), slen);
        if (sym.find('\0') != std::string::npos) {
            out_error = "GRDL symbol contains NUL";
            return DynlibStatus::BadHeader;
        }
        if (!seen.insert(sym).second) {
            out_error = "duplicate symbol in GRDL: " + sym;
            return DynlibStatus::DuplicateSymbol;
        }
        tmp.symbols.push_back(std::move(sym));
        cursor += slen;
    }

    uint64_t seen_payload = 0ull;
    uint32_t payload_crc = 0u;
    tmp.modules.reserve(mod_count);
    for (uint32_t i = 0u; i < mod_count; ++i) {
        if (8u > len - cursor) {
            out_error = "truncated GRDL module header";
            return DynlibStatus::Truncated;
        }
        const uint32_t mkind = detail::get_u32(raw + cursor);
        const uint32_t msize = detail::get_u32(raw + cursor + 4u);
        cursor += 8u;
        if (!detail::payload_kind_supported(mkind)) {
            out_error = "unsupported GRDL module payload kind";
            return DynlibStatus::UnsupportedPayload;
        }
        if (i == 0u && mkind != payload_kind) {
            out_error = "GRDL header payload_kind mismatch";
            return DynlibStatus::BadHeader;
        }
        if (msize == 0u || static_cast<uint64_t>(msize) > kGrdlMaxModuleBytes) {
            out_error = "GRDL module size out of bounds";
            return DynlibStatus::OutOfBounds;
        }
        if (msize > len - cursor) {
            out_error = "truncated GRDL module payload";
            return DynlibStatus::Truncated;
        }
        if (contains_spirv_magic_masked(raw + cursor, msize)) {
            out_error = "SPIR-V payload is forbidden in pure-native GRDL";
            return DynlibStatus::ContainsSpirv;
        }
        payload_crc = rdna4crc32(payload_crc, raw + cursor, msize);
        seen_payload += msize;
        DynlibModule mod;
        mod.kind = mkind;
        mod.data.assign(raw + cursor, raw + cursor + msize);
        tmp.modules.push_back(std::move(mod));
        cursor += msize;
    }

    if (cursor != len || seen_payload != declared_payload) {
        out_error = "GRDL trailing bytes or payload size mismatch";
        return DynlibStatus::OutOfBounds;
    }
    if (payload_crc != declared_payload_crc) {
        out_error = "GRDL payload CRC32 mismatch";
        return DynlibStatus::BadPayloadCrc;
    }
    out = std::move(tmp);
    return DynlibStatus::Ok;
}

inline DynlibStatus write_dynlib_file_secure(const std::string &path,
                                             const std::vector<uint8_t> &bytes,
                                             std::string &out_error) {
    if (path.empty() || path.find('\0') != std::string::npos || bytes.empty() ||
        static_cast<uint64_t>(bytes.size()) > kGrdlMaxFileBytes) {
        out_error = "invalid GRDL output path or size";
        return DynlibStatus::InvalidArgument;
    }
    struct stat lst{};
    if (lstat(path.c_str(), &lst) == 0 && S_ISLNK(lst.st_mode)) {
        out_error = "refusing to overwrite symlink GRDL path";
        return DynlibStatus::IoError;
    }

    static std::atomic<uint64_t> s_tmp_seq{0ull};
    const uint64_t seq = s_tmp_seq.fetch_add(1ull, std::memory_order_relaxed);
    const std::string tmp_path =
        path + ".tmp." + std::to_string(static_cast<long>(getpid())) + "." +
        std::to_string(static_cast<unsigned long long>(seq));
    const int fd = open(tmp_path.c_str(),
                        O_CREAT | O_EXCL | O_NOFOLLOW | O_WRONLY | O_CLOEXEC,
                        0644);
    if (fd < 0) {
        out_error = std::string("open temp GRDL failed: ") + std::strerror(errno);
        return DynlibStatus::IoError;
    }
    size_t written = 0u;
    bool ok = true;
    while (written < bytes.size()) {
        const ssize_t n = write(fd, bytes.data() + written, bytes.size() - written);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            out_error = std::string("write GRDL failed: ") + std::strerror(n == 0 ? EIO : errno);
            ok = false;
            break;
        }
        written += static_cast<size_t>(n);
    }
    if (ok && fsync(fd) != 0) {
        const int en = errno;
        if (en != EPERM && en != EACCES && en != ENOTSUP) {
            out_error = std::string("fsync GRDL failed: ") + std::strerror(en);
            ok = false;
        }
    }
    if (close(fd) != 0 && ok) {
        out_error = std::string("close GRDL failed: ") + std::strerror(errno);
        ok = false;
    }
    if (!ok) {
        (void)unlink(tmp_path.c_str());
        return DynlibStatus::IoError;
    }
    if (rename(tmp_path.c_str(), path.c_str()) != 0) {
        out_error = std::string("rename GRDL failed: ") + std::strerror(errno);
        (void)unlink(tmp_path.c_str());
        return DynlibStatus::IoError;
    }
    return DynlibStatus::Ok;
}

inline DynlibStatus read_dynlib_file_secure(const std::string &path,
                                            std::vector<uint8_t> &out_bytes,
                                            std::string &out_error) {
    out_bytes.clear();
    if (path.empty() || path.find('\0') != std::string::npos) {
        out_error = "invalid GRDL input path";
        return DynlibStatus::InvalidArgument;
    }
    const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        out_error = std::string("open GRDL failed: ") + std::strerror(errno);
        return DynlibStatus::IoError;
    }
    struct stat sb{};
    if (fstat(fd, &sb) != 0) {
        out_error = std::string("fstat GRDL failed: ") + std::strerror(errno);
        (void)close(fd);
        return DynlibStatus::IoError;
    }
    if (!S_ISREG(sb.st_mode)) {
        out_error = "GRDL path is not a regular file";
        (void)close(fd);
        return DynlibStatus::IoError;
    }
    if (sb.st_size < static_cast<off_t>(kGrdlHeaderBytes)) {
        out_error = "truncated GRDL file";
        (void)close(fd);
        return DynlibStatus::Truncated;
    }
    if (static_cast<uint64_t>(sb.st_size) > kGrdlMaxFileBytes) {
        out_error = "GRDL file exceeds maximum size";
        (void)close(fd);
        return DynlibStatus::OutOfBounds;
    }

    const size_t total = static_cast<size_t>(sb.st_size);
    out_bytes.resize(total);
    size_t got = 0u;
    while (got < total) {
        const ssize_t n = read(fd, out_bytes.data() + got, total - got);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            out_error = std::string("read GRDL failed: ") + std::strerror(n == 0 ? EIO : errno);
            out_bytes.clear();
            (void)close(fd);
            return DynlibStatus::IoError;
        }
        got += static_cast<size_t>(n);
    }
    (void)close(fd);
    return DynlibStatus::Ok;
}

inline DynlibStatus resolve_dynlib_symbols(
    const std::vector<std::string> &requested,
    const std::vector<const DynlibContainer *> &libs,
    std::vector<ResolvedDynlibSymbol> &out_resolved,
    std::string &out_error) {
    out_resolved.clear();
    std::unordered_map<std::string, size_t> sym_to_lib;
    for (size_t li = 0u; li < libs.size(); ++li) {
        const auto *lib = libs[li];
        if (!lib) {
            continue;
        }
        for (const auto &sym : lib->symbols) {
            auto [it, inserted] = sym_to_lib.emplace(sym, li);
            if (!inserted) {
                for (const auto &req : requested) {
                    if (req == sym) {
                        out_error = "ambiguous symbol across dynamic libraries: " + sym;
                        return DynlibStatus::AmbiguousSymbol;
                    }
                }
            }
        }
    }
    out_resolved.reserve(requested.size());
    for (const auto &req : requested) {
        auto it = sym_to_lib.find(req);
        if (it == sym_to_lib.end()) {
            out_error = "unresolved symbol in preloaded dynamic libraries: " + req;
            return DynlibStatus::MissingSymbol;
        }
        ResolvedDynlibSymbol r;
        r.symbol = req;
        r.library_index = it->second;
        r.module_index = 0u;
        out_resolved.push_back(std::move(r));
    }
    return DynlibStatus::Ok;
}

inline uint64_t fnv1a_bitcode_hash(const uint8_t *data, size_t len) {
    uint64_t h = 14695981039346656037ull;
    if (!data) {
        return h;
    }
    for (size_t i = 0u; i < len; ++i) {
        h ^= static_cast<uint64_t>(data[i]);
        h *= 1099511628211ull;
    }
    return h;
}

struct CrossLibLinkedCandidate {
    std::string entry_name;
    const uint8_t *bitcode = nullptr;
    size_t bitcode_len = 0u;
    bool same_library = false;
    std::string link_name; /* specializedName alias if distinct from entry_name */
};

struct CrossLibLinkedPlan {
    std::vector<std::string> all_names;
    std::vector<size_t> external_candidate_idxs;
    size_t unique_external_modules = 0u;
};

/* Deduplicate same-library and cross-library linkedFunctions candidates, hashing
 * bitcode blobs with exact byte-comparison fallback so distinct MTLLibraries
 * never collide and identical blobs are counted once. */
inline bool plan_cross_library_linked_targets(
    const std::vector<CrossLibLinkedCandidate> &candidates,
    CrossLibLinkedPlan &out,
    std::string &out_error) {
    out = {};
    struct SeenSym {
        bool same_library = false;
        uint64_t hash = 0ull;
        const uint8_t *bitcode = nullptr;
        size_t bitcode_len = 0u;
    };
    std::unordered_map<std::string, SeenSym> seen_syms;
    struct SeenMod {
        const uint8_t *bitcode = nullptr;
        size_t bitcode_len = 0u;
    };
    std::unordered_map<uint64_t, std::vector<SeenMod>> seen_mods;

    auto same_bytes = [](const uint8_t *a, size_t alen, const uint8_t *b, size_t blen) -> bool {
        if (alen != blen) return false;
        if (a == b || alen == 0u) return true;
        return std::memcmp(a, b, alen) == 0;
    };

    for (size_t i = 0u; i < candidates.size(); ++i) {
        const auto &c = candidates[i];
        if (c.entry_name.empty() || c.entry_name.find('\0') != std::string::npos) {
            out = {};
            out_error = "linked function missing or invalid entry name";
            return false;
        }
        if (!c.same_library && (!c.bitcode || c.bitcode_len == 0u)) {
            out = {};
            out_error = "cross-library linked function missing AIR bitcode: " + c.entry_name;
            return false;
        }
        const std::string &sym_key = c.link_name.empty() ? c.entry_name : c.link_name;
        const uint64_t h = c.same_library ? 0ull : fnv1a_bitcode_hash(c.bitcode, c.bitcode_len);
        auto sit = seen_syms.find(sym_key);
        if (sit != seen_syms.end()) {
            if (sit->second.same_library != c.same_library ||
                (!c.same_library &&
                 (sit->second.hash != h ||
                  !same_bytes(sit->second.bitcode, sit->second.bitcode_len,
                              c.bitcode, c.bitcode_len)))) {
                out = {};
                out_error = "ambiguous linked function across libraries: " + sym_key;
                return false;
            }
            continue;
        }
        seen_syms.emplace(sym_key, SeenSym{c.same_library, h, c.bitcode, c.bitcode_len});
        out.all_names.push_back(sym_key);
        if (!c.same_library) {
            out.external_candidate_idxs.push_back(i);
            auto &bucket = seen_mods[h];
            bool found_mod = false;
            for (const auto &m : bucket) {
                if (same_bytes(m.bitcode, m.bitcode_len, c.bitcode, c.bitcode_len)) {
                    found_mod = true;
                    break;
                }
            }
            if (!found_mod) {
                bucket.push_back({c.bitcode, c.bitcode_len});
                ++out.unique_external_modules;
            }
        }
    }
    return true;
}

} // namespace gm::native::dynlib

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_DYNLIB_PURE_H */
