/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_binary_archive_pure.h - Pure C++17 "GRBA" v4 multi-entry binary
 * archive codec, canonical key builders, ELF/zero-SPIR-V guards, and
 * hardened O_NOFOLLOW file I/O for pure-native MTLBinaryArchive.
 *
 * Reuses gm_native_cache.h (Sha256, NativeShaderConfig, FunctionConstantEntry,
 * kGrbaMagic/V2/V3, kGrbaV3MaxArchiveBytes, is_seatbelt_nonfatal_fsync_errno).
 * Reads and writes archives via POSIX file descriptors without mmap.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_BINARY_ARCHIVE_PURE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_BINARY_ARCHIVE_PURE_H

#include "gm_native_ws_policy.h"
#include "gm_native_cache.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace gm::native::ba {

inline constexpr uint32_t kGrbaVersionV4      = 4u;
inline constexpr uint32_t kGrbaV4HeaderBytes  = 128u;
inline constexpr uint32_t kGrbaV4EntryBytes   = 120u;
inline constexpr uint32_t kGrbaV4MaxEntries   = 4096u;
inline constexpr uint32_t kMaxInlineBuffers   = 5u;
inline constexpr uint32_t kMaxColorTargets    = 8u;
inline constexpr uint32_t kMaxPsInputMaps     = 32u;
inline constexpr uint32_t kMaxInlineSamplers  = 16u;
inline constexpr uint32_t kMaxCodeDwords      = 1024u * 1024u;
inline constexpr uint32_t kMaxFuncConstants   = 1024u;

enum class ArchiveEntryKind : uint32_t {
    Invalid  = 0u,
    Compute  = 1u,
    Render   = 2u,
    Function = 3u,
    Mesh     = 4u, /* MeshPipelineCachePayload */
};

struct ArchiveEnv {
    uint32_t     gfx_level = 0u;
    uint32_t     garnet_abi_version = 1u;
    Sha256Digest compiler_info_digest = {};
    std::string  mesa_commit;
};

struct ArchiveBlendState {
    uint8_t  blend_enable = 0u;
    uint8_t  write_mask   = 0xFu;
    uint16_t pad          = 0u;
    uint32_t src_rgb      = 0u;
    uint32_t dst_rgb      = 0u;
    uint32_t op_rgb       = 0u;
    uint32_t src_alpha    = 0u;
    uint32_t dst_alpha    = 0u;
    uint32_t op_alpha     = 0u;
};

struct ArchiveComputePayload {
    NativeShaderConfig    shader_config = {};
    uint32_t              wave_size = 64u;
    uint32_t              num_user_sgprs = 4u;
    uint32_t              inline_buffer_mask = 0u;
    uint32_t              exec_size_bytes = 0u;
    uint32_t              flags = 0u; /* b0=tg_size_sgpr, b1=simd32, b2=grid_tiles, b3=icb, b4=partial */
    uint32_t              local_size[3] = {64u, 1u, 1u};
    std::vector<uint32_t> bindings; /* NativeKernelBindings::to_words() */
    std::vector<uint32_t> code_dwords;
    std::vector<uint8_t>  elf_bytes;
    std::string           entry_name;
};

struct ArchiveGfxStagePayload {
    NativeShaderConfig                   shader_config = {};
    uint32_t                             wave_size = 64u;
    uint32_t                             num_user_sgprs = 4u;
    uint8_t                              uses_stage_table = 0u;
    uint8_t                              num_inline_buffers = 0u;
    uint8_t                              inline_buffer_slots[kMaxInlineBuffers] = {};
    std::vector<std::array<uint32_t, 4>> inline_samplers;
    std::vector<uint32_t>                code_dwords;
    std::vector<uint8_t>                 elf_bytes;
};

struct ArchiveRenderPayload {
    ArchiveGfxStagePayload vs;
    uint8_t                has_fragment = 0u;
    ArchiveGfxStagePayload fs;
    uint32_t               spi_vs_out_config = 0u;
    uint32_t               spi_shader_pos_format = 4u;
    uint32_t               spi_shader_z_format = 0u;
    uint32_t               spi_shader_col_format = 0u;
    uint32_t               spi_ps_input_ena = 0u;
    uint32_t               spi_ps_input_addr = 0u;
    uint32_t               spi_ps_in_control = 0u;
    uint32_t               pa_cl_vs_out_cntl = 0u;
    uint32_t               ngg_max_workgroup_size = 128u;
    uint32_t               vs_out_count = 0u;
    /* Subgroup limits of a culling vertex shader, zero without culling. */
    uint32_t               ngg_max_esverts = 0u;
    uint32_t               ngg_max_gsprims = 0u;
    uint32_t               ngg_max_out_verts = 0u;
    uint32_t               num_ps_inputs = 0u;
    uint32_t               ps_input_map[kMaxPsInputMaps] = {};
    uint32_t               io_flags = 0u;
    uint32_t               sample_count = 1u;
    ArchiveBlendState      blends[kMaxColorTargets] = {};
    uint32_t               db_shader_control = 0u;
    uint8_t                ps_color_fetch_mask = 0u;
    uint32_t               spi_shader_idx_format = 0u;
};

struct ArchiveFunctionPayload {
    uint32_t                           function_type = 0u;
    std::string                        entry_name;
    std::vector<uint8_t>               bitcode_bytes;
    std::vector<FunctionConstantEntry> func_constants;
};

struct ArchiveEntry {
    ArchiveEntryKind     kind = ArchiveEntryKind::Invalid;
    Sha256Digest         key = {};
    std::vector<uint8_t> payload;
};

struct ArchiveContainer {
    ArchiveEnv                env;
    std::vector<ArchiveEntry> entries;
};

struct RenderColorKeyDesc {
    uint32_t pixel_format = 0u;
    uint8_t  blend_enable = 0u;
    uint8_t  write_mask   = 0xFu;
    uint32_t src_rgb      = 0u;
    uint32_t dst_rgb      = 0u;
    uint32_t op_rgb       = 0u;
    uint32_t src_alpha    = 0u;
    uint32_t dst_alpha    = 0u;
    uint32_t op_alpha     = 0u;
};

struct VertexLayoutKeyDesc {
    uint32_t index = 0u;
    uint32_t stride = 0u;
    uint32_t step_function = 0u;
    uint32_t step_rate = 1u;
};

struct VertexAttribKeyDesc {
    uint32_t index = 0u;
    uint32_t format = 0u;
    uint32_t buffer_index = 0u;
    uint32_t offset = 0u;
};

struct ComputeKeyInput {
    const uint8_t                     *air_bitcode = nullptr;
    size_t                             air_bitcode_size = 0u;
    std::string                        entry_name;
    std::vector<FunctionConstantEntry> func_constants;
    bool                               support_icb = false;
    ArchiveEnv                         env;
};

struct RenderKeyInput {
    const uint8_t                     *vs_bitcode = nullptr;
    size_t                             vs_bitcode_size = 0u;
    std::string                        vs_entry_name;
    std::vector<FunctionConstantEntry> vs_func_constants;
    bool                               has_fs = false;
    const uint8_t                     *fs_bitcode = nullptr;
    size_t                             fs_bitcode_size = 0u;
    std::string                        fs_entry_name;
    std::vector<FunctionConstantEntry> fs_func_constants;
    uint32_t                           sample_count = 1u;
    bool                               alpha_to_coverage = false;
    bool                               alpha_to_one = false;
    uint32_t                           depth_format = 0u;
    uint32_t                           stencil_format = 0u;
    uint32_t                           max_vertex_amp_count = 1u;
    bool                               is_rasterization_enabled = true;
    uint32_t                           input_primitive_topology = 0u;
    uint32_t                           max_tessellation_factor = 16u;
    uint32_t                           tessellation_factor_step = 0u;
    uint32_t                           tessellation_factor_format = 0u;
    uint32_t                           tessellation_winding_order = 0u;
    uint32_t                           tessellation_partition_mode = 0u;
    bool                               support_icb = false;
    std::vector<Sha256Digest>          linked_function_digests;
    std::vector<Sha256Digest>          preloaded_function_digests;
    RenderColorKeyDesc                 colors[kMaxColorTargets] = {};
    std::vector<VertexLayoutKeyDesc>   vertex_layouts;
    std::vector<VertexAttribKeyDesc>   vertex_attribs;
    ArchiveEnv                         env;
};

struct FunctionKeyInput {
    const uint8_t                     *air_bitcode = nullptr;
    size_t                             air_bitcode_size = 0u;
    std::string                        entry_name;
    std::vector<FunctionConstantEntry> func_constants;
    uint32_t                           function_type = 0u;
    std::string                        specialized_name;
    uint64_t                           descriptor_options = 0u;
    ArchiveEnv                         env;
};

namespace detail {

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

inline void append_u8(std::vector<uint8_t> &out, uint8_t v) {
    out.push_back(v);
}

inline void append_u32(std::vector<uint8_t> &out, uint32_t v) {
    uint8_t b[4];
    put_le32(b, v);
    out.insert(out.end(), b, b + 4);
}

inline void append_bytes(std::vector<uint8_t> &out, const void *data, size_t len) {
    append_u32(out, static_cast<uint32_t>(len));
    if (len > 0u && data) {
        const auto *p = static_cast<const uint8_t *>(data);
        out.insert(out.end(), p, p + len);
    }
}

inline void append_str(std::vector<uint8_t> &out, const std::string &s) {
    append_bytes(out, s.data(), s.size());
}

inline void append_shader_cfg(std::vector<uint8_t> &out, const NativeShaderConfig &cfg) {
    append_u32(out, cfg.num_sgprs);
    append_u32(out, cfg.num_vgprs);
    append_u32(out, cfg.num_shared_vgprs);
    append_u32(out, cfg.spilled_sgprs);
    append_u32(out, cfg.spilled_vgprs);
    append_u32(out, cfg.lds_size);
    append_u32(out, cfg.spi_ps_input_ena);
    append_u32(out, cfg.spi_ps_input_addr);
    append_u32(out, cfg.float_mode);
    append_u32(out, cfg.scratch_bytes_per_wave);
    append_u32(out, cfg.rsrc1);
    append_u32(out, cfg.rsrc2);
    append_u32(out, cfg.rsrc3);
    append_u32(out, cfg.flags);
    append_u32(out, cfg.wave_size);
    append_u32(out, cfg.exec_size_bytes);
}

struct Reader {
    const uint8_t *data = nullptr;
    size_t len = 0u;
    size_t pos = 0u;

    bool read_u8(uint8_t &out) {
        if (pos >= len) return false;
        out = data[pos++];
        return true;
    }
    bool read_u32(uint32_t &out) {
        if (len - pos < 4u) return false;
        out = get_le32(data + pos);
        pos += 4u;
        return true;
    }
    bool read_bytes(std::vector<uint8_t> &out, uint32_t max_len = static_cast<uint32_t>(kGrbaV3MaxArchiveBytes)) {
        uint32_t n = 0u;
        if (!read_u32(n) || n > max_len || len - pos < n) return false;
        out.assign(data + pos, data + pos + n);
        pos += n;
        return true;
    }
    bool read_str(std::string &out, uint32_t max_len = 65536u) {
        uint32_t n = 0u;
        if (!read_u32(n) || n > max_len || len - pos < n) return false;
        out.assign(reinterpret_cast<const char *>(data + pos), n);
        pos += n;
        return true;
    }
    bool read_shader_cfg(NativeShaderConfig &cfg) {
        return read_u32(cfg.num_sgprs) &&
               read_u32(cfg.num_vgprs) &&
               read_u32(cfg.num_shared_vgprs) &&
               read_u32(cfg.spilled_sgprs) &&
               read_u32(cfg.spilled_vgprs) &&
               read_u32(cfg.lds_size) &&
               read_u32(cfg.spi_ps_input_ena) &&
               read_u32(cfg.spi_ps_input_addr) &&
               read_u32(cfg.float_mode) &&
               read_u32(cfg.scratch_bytes_per_wave) &&
               read_u32(cfg.rsrc1) &&
               read_u32(cfg.rsrc2) &&
               read_u32(cfg.rsrc3) &&
               read_u32(cfg.flags) &&
               read_u32(cfg.wave_size) &&
               read_u32(cfg.exec_size_bytes);
    }
};

inline void hash_sorted_func_constants(Sha256 &h,
                                       const std::vector<FunctionConstantEntry> &fcs) {
    std::vector<const FunctionConstantEntry *> sorted;
    sorted.reserve(fcs.size());
    for (const auto &fc : fcs) sorted.push_back(&fc);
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

inline void hash_env(Sha256 &h, const ArchiveEnv &env) {
    h.update_u32(env.gfx_level);
    h.update_u32(env.garnet_abi_version);
    h.update(env.compiler_info_digest.data(), env.compiler_info_digest.size());
    h.update_len_str(env.mesa_commit);
}

inline bool write_all_fd(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0u;
    while (off < len) {
        const ssize_t n = ::write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

inline bool read_all_fd(int fd, uint8_t *buf, size_t len) {
    size_t off = 0u;
    while (off < len) {
        const ssize_t n = ::read(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

} // namespace detail

/* Default-ON kill-switch: GARNET_NATIVE_BINARY_ARCHIVE=0 disables archives. */
inline bool native_binary_archive_enabled(const char *env_val) {
    if (!env_val || env_val[0] == '\0') {
        return true;
    }
    return !(env_val[0] == '0' && env_val[1] == '\0');
}

/* WindowServer MUST always return false regardless of env. */
inline bool native_supports_binary_archives(bool is_window_server, const char *env_val) {
    if (ws_refuses(is_window_server, WsFeature::BinaryArchives)) {
        return false;
    }
    return native_binary_archive_enabled(env_val);
}

inline uint64_t hash_mesa_commit(const std::string &commit) {
    const Sha256Digest d = Sha256::hash_bytes(commit.data(), commit.size());
    return detail::get_le64(d.data());
}

/* Volatile XOR mask prevents compiler constant folding from embedding raw SPIR-V magic in .text/.rodata. */
inline bool payload_contains_spirv_magic(const uint8_t *data, size_t len) {
    if (!data || len < 4u) {
        return false;
    }
    const volatile uint32_t mask_v = 0x5A5A5A5Au;
    const uint32_t mask = mask_v;
    const uint32_t target_le = 0x5D795859u; /* LE magic ^ 0x5A5A5A5A */
    const uint32_t target_be = 0x5958795Du; /* BE magic ^ 0x5A5A5A5A */
    for (size_t off = 0u; off + 4u <= len; off += 4u) {
        const uint32_t x = detail::get_le32(data + off) ^ mask;
        if (x == target_le || x == target_be) {
            return true;
        }
    }
    return false;
}

inline bool validate_gfx12_elf_if_present(const uint8_t *elf, size_t len) {
    if (len == 0u) {
        return true;
    }
    if (!elf || len < 64u) {
        return false;
    }
    if (elf[0] != 0x7Fu || elf[1] != 'E' || elf[2] != 'L' || elf[3] != 'F') {
        return false;
    }
    if (elf[4] != 2u || elf[5] != 1u) { /* ELFCLASS64 + ELFDATA2LSB */
        return false;
    }
    const uint32_t e_flags = detail::get_le32(elf + 48u);
    const uint32_t mach = e_flags & 0xFFu;
    return mach == 0x48u || mach == 0x4Eu;
}

inline Sha256Digest compute_archive_compute_key(const ComputeKeyInput &in) {
    Sha256 h;
    static constexpr char kDomain[] = "GARNET-GRBA-V4-COMPUTE";
    h.update(kDomain, sizeof(kDomain) - 1u);
    h.update_len_bytes(in.air_bitcode, in.air_bitcode_size);
    h.update_len_str(in.entry_name);
    detail::hash_sorted_func_constants(h, in.func_constants);
    h.update_u32(in.support_icb ? 1u : 0u);
    detail::hash_env(h, in.env);
    return h.finish();
}

inline Sha256Digest compute_archive_render_key(const RenderKeyInput &in) {
    Sha256 h;
    static constexpr char kDomain[] = "GARNET-GRBA-V4-RENDER";
    h.update(kDomain, sizeof(kDomain) - 1u);
    h.update_len_bytes(in.vs_bitcode, in.vs_bitcode_size);
    h.update_len_str(in.vs_entry_name);
    detail::hash_sorted_func_constants(h, in.vs_func_constants);
    h.update_u32(in.has_fs ? 1u : 0u);
    if (in.has_fs) {
        h.update_len_bytes(in.fs_bitcode, in.fs_bitcode_size);
        h.update_len_str(in.fs_entry_name);
        detail::hash_sorted_func_constants(h, in.fs_func_constants);
    }
    h.update_u32(in.sample_count);
    h.update_u32((in.alpha_to_coverage ? 1u : 0u) | (in.alpha_to_one ? 2u : 0u));
    h.update_u32(in.depth_format);
    h.update_u32(in.stencil_format);
    h.update_u32(in.max_vertex_amp_count);
    h.update_u32(in.is_rasterization_enabled ? 1u : 0u);
    h.update_u32(in.input_primitive_topology);
    h.update_u32(in.max_tessellation_factor);
    h.update_u32(in.tessellation_factor_step);
    h.update_u32(in.tessellation_factor_format);
    h.update_u32(in.tessellation_winding_order);
    h.update_u32(in.tessellation_partition_mode);
    h.update_u32(in.support_icb ? 1u : 0u);
    auto hash_digests = [&h](const std::vector<Sha256Digest> &digests) {
        std::vector<Sha256Digest> sorted = digests;
        std::sort(sorted.begin(), sorted.end());
        h.update_u32(static_cast<uint32_t>(sorted.size()));
        for (const auto &digest : sorted) {
            h.update(digest.data(), digest.size());
        }
    };
    hash_digests(in.linked_function_digests);
    hash_digests(in.preloaded_function_digests);
    for (uint32_t i = 0u; i < kMaxColorTargets; ++i) {
        const auto &c = in.colors[i];
        h.update_u32(c.pixel_format);
        h.update_u32(static_cast<uint32_t>(c.blend_enable) |
                     (static_cast<uint32_t>(c.write_mask) << 8u));
        h.update_u32(c.src_rgb);
        h.update_u32(c.dst_rgb);
        h.update_u32(c.op_rgb);
        h.update_u32(c.src_alpha);
        h.update_u32(c.dst_alpha);
        h.update_u32(c.op_alpha);
    }
    std::vector<VertexLayoutKeyDesc> layouts = in.vertex_layouts;
    std::sort(layouts.begin(), layouts.end(),
              [](const VertexLayoutKeyDesc &a, const VertexLayoutKeyDesc &b) {
                  return a.index < b.index;
              });
    h.update_u32(static_cast<uint32_t>(layouts.size()));
    for (const auto &l : layouts) {
        h.update_u32(l.index);
        h.update_u32(l.stride);
        h.update_u32(l.step_function);
        h.update_u32(l.step_rate);
    }
    std::vector<VertexAttribKeyDesc> attribs = in.vertex_attribs;
    std::sort(attribs.begin(), attribs.end(),
              [](const VertexAttribKeyDesc &a, const VertexAttribKeyDesc &b) {
                  return a.index < b.index;
              });
    h.update_u32(static_cast<uint32_t>(attribs.size()));
    for (const auto &a : attribs) {
        h.update_u32(a.index);
        h.update_u32(a.format);
        h.update_u32(a.buffer_index);
        h.update_u32(a.offset);
    }
    detail::hash_env(h, in.env);
    return h.finish();
}

inline Sha256Digest compute_archive_function_key(const FunctionKeyInput &in) {
    Sha256 h;
    static constexpr char kDomain[] = "GARNET-GRBA-V4-FUNC";
    h.update(kDomain, sizeof(kDomain) - 1u);
    h.update_len_bytes(in.air_bitcode, in.air_bitcode_size);
    h.update_len_str(in.entry_name);
    detail::hash_sorted_func_constants(h, in.func_constants);
    h.update_u32(in.function_type);
    h.update_len_str(in.specialized_name);
    h.update_u64(in.descriptor_options);
    detail::hash_env(h, in.env);
    return h.finish();
}

inline void encode_compute_payload(const ArchiveComputePayload &p, std::vector<uint8_t> &out) {
    out.clear();
    detail::append_shader_cfg(out, p.shader_config);
    detail::append_u32(out, p.wave_size);
    detail::append_u32(out, p.num_user_sgprs);
    detail::append_u32(out, p.inline_buffer_mask);
    detail::append_u32(out, p.exec_size_bytes);
    detail::append_u32(out, p.flags);
    detail::append_u32(out, p.local_size[0]);
    detail::append_u32(out, p.local_size[1]);
    detail::append_u32(out, p.local_size[2]);
    detail::append_u32(out, static_cast<uint32_t>(p.bindings.size()));
    for (uint32_t w : p.bindings) detail::append_u32(out, w);
    detail::append_u32(out, static_cast<uint32_t>(p.code_dwords.size()));
    for (uint32_t dw : p.code_dwords) {
        detail::append_u32(out, dw);
    }
    detail::append_bytes(out, p.elf_bytes.data(), p.elf_bytes.size());
    detail::append_str(out, p.entry_name);
}

inline bool decode_compute_payload(const uint8_t *data, size_t len, ArchiveComputePayload &out) {
    out = {};
    detail::Reader r{data, len, 0u};
    uint32_t n_dw = 0u;
    uint32_t n_bind = 0u;
    if (!r.read_shader_cfg(out.shader_config) ||
        !r.read_u32(out.wave_size) ||
        !r.read_u32(out.num_user_sgprs) ||
        !r.read_u32(out.inline_buffer_mask) ||
        !r.read_u32(out.exec_size_bytes) ||
        !r.read_u32(out.flags) ||
        !r.read_u32(out.local_size[0]) ||
        !r.read_u32(out.local_size[1]) ||
        !r.read_u32(out.local_size[2]) ||
        !r.read_u32(n_bind) || (r.len - r.pos) / 4u < n_bind) {
        return false;
    }
    out.bindings.resize(n_bind);
    for (uint32_t &w : out.bindings) {
        if (!r.read_u32(w)) return false;
    }
    if (!r.read_u32(n_dw) ||
        n_dw > kMaxCodeDwords ||
        (r.len - r.pos) / 4u < n_dw) {
        return false;
    }
    out.code_dwords.resize(n_dw);
    for (uint32_t i = 0u; i < n_dw; ++i) {
        if (!r.read_u32(out.code_dwords[i])) return false;
    }
    if (!r.read_bytes(out.elf_bytes) ||
        !validate_gfx12_elf_if_present(out.elf_bytes.data(), out.elf_bytes.size()) ||
        !r.read_str(out.entry_name) ||
        r.pos != r.len ||
        (out.exec_size_bytes > static_cast<uint64_t>(out.code_dwords.size()) * 4ull)) {
        return false;
    }
    return true;
}

namespace detail {

inline void encode_gfx_stage(const ArchiveGfxStagePayload &s, std::vector<uint8_t> &out) {
    append_shader_cfg(out, s.shader_config);
    append_u32(out, s.wave_size);
    append_u32(out, s.num_user_sgprs);
    append_u8(out, s.uses_stage_table);
    const uint8_t nbuf = std::min<uint8_t>(s.num_inline_buffers, static_cast<uint8_t>(kMaxInlineBuffers));
    append_u8(out, nbuf);
    for (uint32_t i = 0u; i < kMaxInlineBuffers; ++i) {
        append_u8(out, s.inline_buffer_slots[i]);
    }
    append_u32(out, static_cast<uint32_t>(s.inline_samplers.size()));
    for (const auto &smp : s.inline_samplers) {
        for (uint32_t w : smp) append_u32(out, w);
    }
    append_u32(out, static_cast<uint32_t>(s.code_dwords.size()));
    for (uint32_t dw : s.code_dwords) append_u32(out, dw);
    append_bytes(out, s.elf_bytes.data(), s.elf_bytes.size());
}

inline bool decode_gfx_stage(Reader &r, ArchiveGfxStagePayload &s) {
    s = {};
    uint32_t n_smp = 0u;
    uint32_t n_dw = 0u;
    if (!r.read_shader_cfg(s.shader_config) ||
        !r.read_u32(s.wave_size) ||
        !r.read_u32(s.num_user_sgprs) ||
        !r.read_u8(s.uses_stage_table) ||
        !r.read_u8(s.num_inline_buffers) ||
        s.num_inline_buffers > kMaxInlineBuffers) {
        return false;
    }
    for (uint32_t i = 0u; i < kMaxInlineBuffers; ++i) {
        if (!r.read_u8(s.inline_buffer_slots[i])) return false;
    }
    if (!r.read_u32(n_smp) || n_smp > kMaxInlineSamplers) return false;
    s.inline_samplers.resize(n_smp);
    for (uint32_t i = 0u; i < n_smp; ++i) {
        for (uint32_t j = 0u; j < 4u; ++j) {
            if (!r.read_u32(s.inline_samplers[i][j])) return false;
        }
    }
    if (!r.read_u32(n_dw) || n_dw > kMaxCodeDwords || (r.len - r.pos) / 4u < n_dw) return false;
    s.code_dwords.resize(n_dw);
    for (uint32_t i = 0u; i < n_dw; ++i) {
        if (!r.read_u32(s.code_dwords[i])) return false;
    }
    if (!r.read_bytes(s.elf_bytes) ||
        !validate_gfx12_elf_if_present(s.elf_bytes.data(), s.elf_bytes.size())) {
        return false;
    }
    return true;
}

} // namespace detail

inline void encode_render_payload(const ArchiveRenderPayload &p, std::vector<uint8_t> &out) {
    out.clear();
    detail::encode_gfx_stage(p.vs, out);
    detail::append_u8(out, p.has_fragment ? 1u : 0u);
    if (p.has_fragment) {
        detail::encode_gfx_stage(p.fs, out);
    }
    detail::append_u32(out, p.spi_vs_out_config);
    detail::append_u32(out, p.spi_shader_pos_format);
    detail::append_u32(out, p.spi_shader_z_format);
    detail::append_u32(out, p.spi_shader_col_format);
    detail::append_u32(out, p.spi_ps_input_ena);
    detail::append_u32(out, p.spi_ps_input_addr);
    detail::append_u32(out, p.spi_ps_in_control);
    detail::append_u32(out, p.pa_cl_vs_out_cntl);
    detail::append_u32(out, p.ngg_max_workgroup_size);
    detail::append_u32(out, p.vs_out_count);
    detail::append_u32(out, p.ngg_max_esverts);
    detail::append_u32(out, p.ngg_max_gsprims);
    detail::append_u32(out, p.ngg_max_out_verts);
    const uint32_t nps = std::min<uint32_t>(p.num_ps_inputs, kMaxPsInputMaps);
    detail::append_u32(out, nps);
    for (uint32_t i = 0u; i < nps; ++i) {
        detail::append_u32(out, p.ps_input_map[i]);
    }
    detail::append_u32(out, p.io_flags);
    detail::append_u32(out, p.sample_count);
    for (uint32_t i = 0u; i < kMaxColorTargets; ++i) {
        const auto &b = p.blends[i];
        detail::append_u8(out, b.blend_enable);
        detail::append_u8(out, b.write_mask);
        detail::append_u32(out, b.src_rgb);
        detail::append_u32(out, b.dst_rgb);
        detail::append_u32(out, b.op_rgb);
        detail::append_u32(out, b.src_alpha);
        detail::append_u32(out, b.dst_alpha);
        detail::append_u32(out, b.op_alpha);
    }
    detail::append_u32(out, p.db_shader_control);
    detail::append_u8(out, p.ps_color_fetch_mask);
    detail::append_u32(out, p.spi_shader_idx_format);
}

inline bool decode_render_payload(const uint8_t *data, size_t len, ArchiveRenderPayload &out) {
    out = {};
    detail::Reader r{data, len, 0u};
    if (!detail::decode_gfx_stage(r, out.vs) || !r.read_u8(out.has_fragment)) {
        return false;
    }
    if (out.has_fragment > 1u) {
        return false;
    }
    if (out.has_fragment && !detail::decode_gfx_stage(r, out.fs)) {
        return false;
    }
    if (!r.read_u32(out.spi_vs_out_config) ||
        !r.read_u32(out.spi_shader_pos_format) ||
        !r.read_u32(out.spi_shader_z_format) ||
        !r.read_u32(out.spi_shader_col_format) ||
        !r.read_u32(out.spi_ps_input_ena) ||
        !r.read_u32(out.spi_ps_input_addr) ||
        !r.read_u32(out.spi_ps_in_control) ||
        !r.read_u32(out.pa_cl_vs_out_cntl) ||
        !r.read_u32(out.ngg_max_workgroup_size) ||
        !r.read_u32(out.vs_out_count) ||
        !r.read_u32(out.ngg_max_esverts) ||
        !r.read_u32(out.ngg_max_gsprims) ||
        !r.read_u32(out.ngg_max_out_verts) ||
        !r.read_u32(out.num_ps_inputs) ||
        out.num_ps_inputs > kMaxPsInputMaps) {
        return false;
    }
    for (uint32_t i = 0u; i < out.num_ps_inputs; ++i) {
        if (!r.read_u32(out.ps_input_map[i])) return false;
    }
    if (!r.read_u32(out.io_flags) || !r.read_u32(out.sample_count)) {
        return false;
    }
    for (uint32_t i = 0u; i < kMaxColorTargets; ++i) {
        auto &b = out.blends[i];
        if (!r.read_u8(b.blend_enable) ||
            !r.read_u8(b.write_mask) ||
            !r.read_u32(b.src_rgb) ||
            !r.read_u32(b.dst_rgb) ||
            !r.read_u32(b.op_rgb) ||
            !r.read_u32(b.src_alpha) ||
            !r.read_u32(b.dst_alpha) ||
            !r.read_u32(b.op_alpha)) {
            return false;
        }
    }
    if (!r.read_u32(out.db_shader_control) || !r.read_u8(out.ps_color_fetch_mask) ||
        !r.read_u32(out.spi_shader_idx_format)) {
        return false;
    }
    return r.pos == r.len;
}

inline void encode_function_payload(const ArchiveFunctionPayload &p, std::vector<uint8_t> &out) {
    out.clear();
    detail::append_u32(out, p.function_type);
    detail::append_str(out, p.entry_name);
    detail::append_bytes(out, p.bitcode_bytes.data(), p.bitcode_bytes.size());
    detail::append_u32(out, static_cast<uint32_t>(p.func_constants.size()));
    for (const auto &fc : p.func_constants) {
        detail::append_u32(out, fc.index);
        detail::append_u32(out, fc.type);
        detail::append_bytes(out, fc.data.data(), fc.data.size());
    }
}

inline bool decode_function_payload(const uint8_t *data, size_t len, ArchiveFunctionPayload &out) {
    out = {};
    detail::Reader r{data, len, 0u};
    uint32_t n_fc = 0u;
    if (!r.read_u32(out.function_type) ||
        !r.read_str(out.entry_name) ||
        !r.read_bytes(out.bitcode_bytes) ||
        !r.read_u32(n_fc) ||
        n_fc > kMaxFuncConstants) {
        return false;
    }
    out.func_constants.resize(n_fc);
    for (uint32_t i = 0u; i < n_fc; ++i) {
        if (!r.read_u32(out.func_constants[i].index) ||
            !r.read_u32(out.func_constants[i].type) ||
            !r.read_bytes(out.func_constants[i].data, 1024u)) {
            return false;
        }
    }
    return r.pos == r.len;
}

inline const ArchiveEntry *find_archive_entry(const ArchiveContainer &c,
                                              ArchiveEntryKind kind,
                                              const Sha256Digest &key) {
    for (const auto &e : c.entries) {
        if (e.kind == kind && e.key == key) {
            return &e;
        }
    }
    return nullptr;
}

inline CacheStatus upsert_archive_entry(ArchiveContainer &c, ArchiveEntry entry) {
    if (entry.kind != ArchiveEntryKind::Compute &&
        entry.kind != ArchiveEntryKind::Render &&
        entry.kind != ArchiveEntryKind::Function &&
        entry.kind != ArchiveEntryKind::Mesh) {
        return CacheStatus::InvalidArg;
    }
    if (entry.payload.empty()) {
        return CacheStatus::InvalidArg;
    }
    if (payload_contains_spirv_magic(entry.payload.data(), entry.payload.size())) {
        return CacheStatus::CorruptFormat;
    }
    for (auto &e : c.entries) {
        if (e.kind == entry.kind && e.key == entry.key) {
            e.payload = std::move(entry.payload);
            return CacheStatus::Ok;
        }
    }
    if (c.entries.size() >= kGrbaV4MaxEntries) {
        return CacheStatus::InvalidArg;
    }
    c.entries.push_back(std::move(entry));
    return CacheStatus::Ok;
}

inline bool validate_archive_entry_payload(ArchiveEntryKind kind,
                                           const uint8_t *data,
                                           size_t len,
                                           std::string *out_error) {
    if (payload_contains_spirv_magic(data, len)) {
        if (out_error) *out_error = "archive payload contains forbidden SPIR-V magic";
        return false;
    }
    switch (kind) {
    case ArchiveEntryKind::Compute: {
        ArchiveComputePayload tmp;
        if (!decode_compute_payload(data, len, tmp)) {
            if (out_error) *out_error = "invalid compute archive payload or ELF";
            return false;
        }
        return true;
    }
    case ArchiveEntryKind::Render: {
        ArchiveRenderPayload tmp;
        if (!decode_render_payload(data, len, tmp)) {
            if (out_error) *out_error = "invalid render archive payload or ELF";
            return false;
        }
        return true;
    }
    case ArchiveEntryKind::Function: {
        ArchiveFunctionPayload tmp;
        if (!decode_function_payload(data, len, tmp)) {
            if (out_error) *out_error = "invalid function archive payload";
            return false;
        }
        return true;
    }
    case ArchiveEntryKind::Mesh: {
        MeshPipelineCachePayload tmp;
        if (!decode_mesh_cache_payload(data, len, tmp)) {
            if (out_error) *out_error = "invalid mesh archive payload";
            return false;
        }
        return true;
    }
    default:
        if (out_error) *out_error = "unknown archive entry kind";
        return false;
    }
}

inline CacheStatus serialize_grba_v4(const ArchiveContainer &container,
                                     std::vector<uint8_t> &out_bytes,
                                     std::string *out_error = nullptr) {
    out_bytes.clear();
    if (container.entries.size() > kGrbaV4MaxEntries) {
        if (out_error) *out_error = "archive entry count exceeds limit";
        return CacheStatus::InvalidArg;
    }

    const uint64_t table_bytes =
        static_cast<uint64_t>(container.entries.size()) * kGrbaV4EntryBytes;
    const uint64_t table_end = kGrbaV4HeaderBytes + table_bytes;
    uint64_t total_size = table_end;

    /* Reject duplicates, invalid payloads, SPIR-V magic, and size overflow. */
    for (size_t i = 0u; i < container.entries.size(); ++i) {
        const auto &e = container.entries[i];
        if (e.payload.empty()) {
            if (out_error) *out_error = "empty archive entry payload";
            return CacheStatus::InvalidArg;
        }
        if (!validate_archive_entry_payload(e.kind, e.payload.data(), e.payload.size(), out_error)) {
            return CacheStatus::CorruptFormat;
        }
        for (size_t j = i + 1u; j < container.entries.size(); ++j) {
            if (container.entries[j].kind == e.kind && container.entries[j].key == e.key) {
                if (out_error) *out_error = "duplicate archive entry key";
                return CacheStatus::InvalidArg;
            }
        }
        if (static_cast<uint64_t>(e.payload.size()) > kGrbaV3MaxArchiveBytes - total_size) {
            if (out_error) *out_error = "archive exceeds maximum allowed size";
            return CacheStatus::InvalidArg;
        }
        total_size += static_cast<uint64_t>(e.payload.size());
    }

    out_bytes.assign(static_cast<size_t>(total_size), 0u);
    uint8_t *p = out_bytes.data();

    std::memcpy(p + 0, kGrbaMagic, 4u);
    detail::put_le32(p + 4, kGrbaVersionV4);
    detail::put_le32(p + 8, kGrbaV4HeaderBytes);
    detail::put_le32(p + 12, 0u);
    detail::put_le32(p + 16, container.env.gfx_level);
    detail::put_le32(p + 20, container.env.garnet_abi_version);
    std::memcpy(p + 24, container.env.compiler_info_digest.data(), 32u);
    detail::put_le64(p + 56, hash_mesa_commit(container.env.mesa_commit));
    detail::put_le32(p + 64, static_cast<uint32_t>(container.entries.size()));
    detail::put_le32(p + 68, 0u);
    detail::put_le64(p + 72, total_size);

    uint64_t cursor = table_end;
    for (size_t i = 0u; i < container.entries.size(); ++i) {
        const auto &e = container.entries[i];
        uint8_t *ep = p + kGrbaV4HeaderBytes + i * kGrbaV4EntryBytes;
        detail::put_le32(ep + 0, static_cast<uint32_t>(e.kind));
        detail::put_le32(ep + 4, 0u);
        std::memcpy(ep + 8, e.key.data(), 32u);
        detail::put_le64(ep + 40, cursor);
        detail::put_le64(ep + 48, static_cast<uint64_t>(e.payload.size()));
        const Sha256Digest pd = Sha256::hash_bytes(e.payload.data(), e.payload.size());
        std::memcpy(ep + 56, pd.data(), 32u);
        std::memcpy(p + cursor, e.payload.data(), e.payload.size());
        cursor += static_cast<uint64_t>(e.payload.size());
    }

    Sha256 h;
    h.update(p, 96u);
    h.update(p + kGrbaV4HeaderBytes, static_cast<size_t>(total_size - kGrbaV4HeaderBytes));
    const Sha256Digest whole = h.finish();
    std::memcpy(p + 96u, whole.data(), 32u);
    return CacheStatus::Ok;
}

inline CacheStatus deserialize_grba_v4(const uint8_t *data,
                                       size_t size,
                                       const ArchiveEnv *expected_env,
                                       ArchiveContainer &out_container,
                                       std::string *out_error = nullptr) {
    out_container = {};
    if (!data || size < kGrbaV4HeaderBytes || size > kGrbaV3MaxArchiveBytes) {
        if (out_error) *out_error = "archive file truncated or exceeds size limit";
        return CacheStatus::CorruptFormat;
    }
    if (std::memcmp(data, kGrbaMagic, 4u) != 0) {
        if (out_error) *out_error = "invalid binary archive magic (expected GRBA)";
        return CacheStatus::CorruptFormat;
    }
    const uint32_t ver = detail::get_le32(data + 4);
    if (ver >= 1u && ver <= 3u) {
        if (out_error) *out_error = "incompatible legacy GRBA archive version (expected v4)";
        return CacheStatus::LegacyVersionMiss;
    }
    if (ver != kGrbaVersionV4) {
        if (out_error) *out_error = "unsupported GRBA archive version (expected v4)";
        return CacheStatus::CorruptFormat;
    }
    const uint32_t hdr_size = detail::get_le32(data + 8);
    const uint32_t hdr_flags = detail::get_le32(data + 12);
    const uint32_t gfx_level = detail::get_le32(data + 16);
    const uint32_t abi_ver = detail::get_le32(data + 20);
    Sha256Digest comp_digest = {};
    std::memcpy(comp_digest.data(), data + 24, 32u);
    const uint64_t commit_hash = detail::get_le64(data + 56);
    const uint32_t entry_count = detail::get_le32(data + 64);
    const uint32_t reserved0 = detail::get_le32(data + 68);
    const uint64_t total_size = detail::get_le64(data + 72);

    if (hdr_size != kGrbaV4HeaderBytes || hdr_flags != 0u || reserved0 != 0u ||
        total_size != static_cast<uint64_t>(size) || entry_count > kGrbaV4MaxEntries) {
        if (out_error) *out_error = "invalid GRBA v4 header fields";
        return CacheStatus::CorruptFormat;
    }
    for (size_t i = 80u; i < 96u; ++i) {
        if (data[i] != 0u) {
            if (out_error) *out_error = "non-zero reserved header bytes";
            return CacheStatus::CorruptFormat;
        }
    }

    const uint64_t table_bytes = static_cast<uint64_t>(entry_count) * kGrbaV4EntryBytes;
    const uint64_t table_end = kGrbaV4HeaderBytes + table_bytes;
    if (table_end > total_size) {
        if (out_error) *out_error = "GRBA v4 entry table exceeds file size";
        return CacheStatus::CorruptFormat;
    }

    /* Full-container SHA-256 integrity check. */
    Sha256 h;
    h.update(data, 96u);
    h.update(data + kGrbaV4HeaderBytes, size - kGrbaV4HeaderBytes);
    const Sha256Digest computed = h.finish();
    if (std::memcmp(computed.data(), data + 96u, 32u) != 0) {
        if (out_error) *out_error = "GRBA v4 whole-archive SHA-256 mismatch";
        return CacheStatus::CorruptDigest;
    }

    if (expected_env) {
        if (gfx_level != expected_env->gfx_level ||
            abi_ver != expected_env->garnet_abi_version ||
            comp_digest != expected_env->compiler_info_digest ||
            commit_hash != hash_mesa_commit(expected_env->mesa_commit)) {
            if (out_error) *out_error = "GRBA v4 archive environment mismatch (GPU/ABI/compiler/commit)";
            return CacheStatus::KeyMismatch;
        }
        out_container.env = *expected_env;
    } else {
        out_container.env.gfx_level = gfx_level;
        out_container.env.garnet_abi_version = abi_ver;
        out_container.env.compiler_info_digest = comp_digest;
    }

    std::vector<std::pair<uint64_t, uint64_t>> spans;
    spans.reserve(entry_count);
    out_container.entries.reserve(entry_count);

    for (uint32_t i = 0u; i < entry_count; ++i) {
        const uint8_t *ep = data + kGrbaV4HeaderBytes + static_cast<size_t>(i) * kGrbaV4EntryBytes;
        const auto kind = static_cast<ArchiveEntryKind>(detail::get_le32(ep + 0));
        const uint32_t eflags = detail::get_le32(ep + 4);
        if ((kind != ArchiveEntryKind::Compute &&
             kind != ArchiveEntryKind::Render &&
             kind != ArchiveEntryKind::Function &&
             kind != ArchiveEntryKind::Mesh) ||
            eflags != 0u) {
            if (out_error) *out_error = "invalid GRBA v4 entry kind or flags";
            return CacheStatus::CorruptFormat;
        }
        for (size_t r = 88u; r < kGrbaV4EntryBytes; ++r) {
            if (ep[r] != 0u) {
                if (out_error) *out_error = "non-zero GRBA v4 entry reserved bytes";
                return CacheStatus::CorruptFormat;
            }
        }
        Sha256Digest key = {};
        std::memcpy(key.data(), ep + 8, 32u);
        const uint64_t p_off = detail::get_le64(ep + 40);
        const uint64_t p_len = detail::get_le64(ep + 48);
        if (p_len == 0u || p_off < table_end || p_off > total_size || p_len > total_size - p_off) {
            if (out_error) *out_error = "GRBA v4 entry payload offset/size out of bounds";
            return CacheStatus::CorruptFormat;
        }
        spans.emplace_back(p_off, p_off + p_len);

        const uint8_t *pay = data + p_off;
        const Sha256Digest pd = Sha256::hash_bytes(pay, static_cast<size_t>(p_len));
        if (std::memcmp(pd.data(), ep + 56, 32u) != 0) {
            if (out_error) *out_error = "GRBA v4 entry SHA-256 mismatch";
            return CacheStatus::CorruptDigest;
        }
        if (!validate_archive_entry_payload(kind, pay, static_cast<size_t>(p_len), out_error)) {
            return CacheStatus::CorruptFormat;
        }
        for (const auto &prev : out_container.entries) {
            if (prev.kind == kind && prev.key == key) {
                if (out_error) *out_error = "duplicate GRBA v4 entry key";
                return CacheStatus::CorruptFormat;
            }
        }
        ArchiveEntry entry;
        entry.kind = kind;
        entry.key = key;
        entry.payload.assign(pay, pay + p_len);
        out_container.entries.push_back(std::move(entry));
    }

    std::sort(spans.begin(), spans.end());
    for (size_t i = 1u; i < spans.size(); ++i) {
        if (spans[i].first < spans[i - 1u].second) {
            if (out_error) *out_error = "overlapping GRBA v4 entry payloads";
            return CacheStatus::CorruptFormat;
        }
    }
    return CacheStatus::Ok;
}

inline CacheStatus write_archive_file_atomic(const std::string &path,
                                             const std::vector<uint8_t> &bytes,
                                             int (*fsync_fn)(int fd) = nullptr,
                                             std::string *out_error = nullptr) {
    if (path.empty()) {
        if (out_error) *out_error = "empty archive output path";
        return CacheStatus::InvalidArg;
    }
    static std::atomic<uint64_t> s_nonce{1ull};
    const uint64_t nonce = s_nonce.fetch_add(1ull, std::memory_order_relaxed);
    const std::string tmp =
        path + ".tmp." + std::to_string(static_cast<unsigned long>(getpid())) +
        "." + std::to_string(static_cast<unsigned long long>(nonce));

    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        if (out_error) *out_error = std::string("failed to create temp archive: ") + std::strerror(errno);
        return (errno == ELOOP) ? CacheStatus::SymlinkRefused : CacheStatus::IoError;
    }

    const bool write_ok = detail::write_all_fd(fd, bytes.data(), bytes.size());
    bool sync_ok = true;
    int sync_err = 0;
    if (write_ok) {
        const int rc = fsync_fn ? fsync_fn(fd) : ::fsync(fd);
        if (rc != 0) {
            sync_err = errno;
            if (!is_seatbelt_nonfatal_fsync_errno(sync_err)) {
                sync_ok = false;
            }
        }
    }
    const int close_rc = ::close(fd);
    if (!write_ok || !sync_ok || close_rc != 0) {
        const int saved_err = !write_ok ? errno : (!sync_ok ? sync_err : errno);
        ::unlink(tmp.c_str());
        if (out_error) {
            *out_error = std::string("failed writing temp archive: ") + std::strerror(saved_err);
        }
        return CacheStatus::IoError;
    }
    if (::rename(tmp.c_str(), path.c_str()) != 0) {
        const int e = errno;
        ::unlink(tmp.c_str());
        if (out_error) *out_error = std::string("failed renaming archive: ") + std::strerror(e);
        return CacheStatus::IoError;
    }
    return CacheStatus::Ok;
}

inline CacheStatus read_archive_file_nofollow(const std::string &path,
                                              std::vector<uint8_t> &out_bytes,
                                              std::string *out_error = nullptr) {
    out_bytes.clear();
    if (path.empty()) {
        if (out_error) *out_error = "empty archive input path";
        return CacheStatus::InvalidArg;
    }
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        const int e = errno;
        if (out_error) *out_error = std::string("failed to open archive: ") + std::strerror(e);
        if (e == ELOOP) return CacheStatus::SymlinkRefused;
        if (e == ENOENT) return CacheStatus::Miss;
        return CacheStatus::IoError;
    }
    struct stat st = {};
    if (::fstat(fd, &st) != 0) {
        const int e = errno;
        ::close(fd);
        if (out_error) *out_error = std::string("fstat failed on archive: ") + std::strerror(e);
        return CacheStatus::IoError;
    }
    if (!S_ISREG(st.st_mode) || st.st_size < static_cast<off_t>(kGrbaV4HeaderBytes) ||
        static_cast<uint64_t>(st.st_size) > kGrbaV3MaxArchiveBytes) {
        ::close(fd);
        if (out_error) *out_error = "archive is not a regular file or size out of range";
        return CacheStatus::CorruptFormat;
    }
    out_bytes.resize(static_cast<size_t>(st.st_size));
    const bool ok = detail::read_all_fd(fd, out_bytes.data(), out_bytes.size());
    ::close(fd);
    if (!ok) {
        out_bytes.clear();
        if (out_error) *out_error = "failed reading archive file";
        return CacheStatus::IoError;
    }
    return CacheStatus::Ok;
}

} // namespace gm::native::ba

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_BINARY_ARCHIVE_PURE_H */
