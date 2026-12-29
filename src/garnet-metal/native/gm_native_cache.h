/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_cache.h - Pure-native "GRBA" v3 atomic disk ISA cache (SHA-256
 * keyed and integrity-verified, O_CREAT|O_EXCL|O_NOFOLLOW + rename(),
 * non-fatal Seatbelt fsync, zero mmap, bundle/codesign directory partitioning,
 * graceful legacy v2 miss/invalidation) and background gm_pretranslate worker
 * pool with atomic foreground preemption and GARNET_PRETRANSLATE=0 kill-switch.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_CACHE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_CACHE_H

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

struct ac_compiler_info;
struct ac_shader_config;

namespace gm::native {

inline constexpr char     kGrbaMagic[4]          = {'G', 'R', 'B', 'A'};
inline constexpr uint32_t kGrbaVersionV2             = 2u;
inline constexpr uint32_t kGrbaVersionV3             = 3u;
inline constexpr uint32_t kPrewarmGrbaVersionV4      = 4u;
inline constexpr uint32_t kGrbaV3HeaderBytes         = 128u;
inline constexpr uint32_t kPrewarmGrbaV4HeaderBytes  = 160u;
inline constexpr uint32_t kGrbaV3ShaderCfgBytes      = 64u;
inline constexpr uint64_t kGrbaV3MaxArchiveBytes     = 64ull * 1024ull * 1024ull;
inline constexpr const char *kDefaultPsoPrewarmDir =
    "/Library/Application Support/Garnet/cache/pso-prewarm";

using Sha256Digest = std::array<uint8_t, 32>;

/* Standalone FIPS 180-4 SHA-256 hasher (identical across Linux and macOS). */
class Sha256 {
public:
    Sha256();
    void update(const void *data, size_t len);
    void update_u32(uint32_t v);
    void update_u64(uint64_t v);
    void update_len_bytes(const void *data, size_t len);
    void update_len_str(const std::string &s);
    Sha256Digest finish();

    static Sha256Digest hash_bytes(const void *data, size_t len);
    static std::string to_hex(const Sha256Digest &d);

private:
    void transform(const uint8_t block[64]);

    uint32_t state_[8];
    uint64_t bitlen_;
    uint8_t  buf_[64];
    size_t   used_;
};

/*
 * Deterministic digest of Mesa struct ac_compiler_info (serializes every
 * semantic field explicitly; never hashes uninitialized padding bytes).
 */
Sha256Digest compute_compiler_info_digest(const struct ac_compiler_info *info,
                                          uint32_t family = 0u,
                                          uint32_t chip_rev = 0u);

/* Fixed little-endian serialization of Mesa struct ac_shader_config (64 bytes). */
struct NativeShaderConfig {
    uint32_t num_sgprs              = 0;
    uint32_t num_vgprs              = 0;
    uint32_t num_shared_vgprs       = 0;
    uint32_t spilled_sgprs          = 0;
    uint32_t spilled_vgprs          = 0;
    uint32_t lds_size               = 0;
    uint32_t spi_ps_input_ena       = 0;
    uint32_t spi_ps_input_addr      = 0;
    uint32_t float_mode             = 0;
    uint32_t scratch_bytes_per_wave = 0;
    uint32_t rsrc1                  = 0;
    uint32_t rsrc2                  = 0;
    uint32_t rsrc3                  = 0;
    uint32_t flags                  = 0; /* bit 0: wgp_mode, bit 1: mem_ordered */
    uint32_t wave_size              = 64;
    uint32_t exec_size_bytes        = 0;

    static NativeShaderConfig from_ac_shader_config(const struct ac_shader_config *ac,
                                                    uint32_t wave_size,
                                                    uint32_t exec_size_bytes);
    void to_ac_shader_config(struct ac_shader_config *ac) const;
};
static_assert(sizeof(NativeShaderConfig) == kGrbaV3ShaderCfgBytes,
              "NativeShaderConfig wire size must be 64 bytes");

struct FunctionConstantEntry {
    uint32_t index = 0;
    uint32_t type  = 0;
    std::vector<uint8_t> data;
};

struct IsaCacheKeyInput {
    const uint8_t *air_bitcode       = nullptr;
    size_t         air_bitcode_size  = 0;
    std::string    function_name;
    std::vector<FunctionConstantEntry> function_constants;
    uint32_t       gfx_level         = 0;
    Sha256Digest   compiler_info_digest = {};
    std::string    mesa_commit;
    uint32_t       garnet_abi_version = 1u;
};

/*
 * Compute canonical "GRBA" v3 SHA-256 key over:
 * (AIR bitcode, function name, sorted function constants, gfx_level,
 *  ac_compiler_info digest, Mesa commit, Garnet ABI version).
 */
Sha256Digest compute_isa_cache_key(const IsaCacheKeyInput &in);

struct IsaCacheEntry {
    Sha256Digest         key = {};
    uint32_t             gfx_level = 0;
    uint32_t             garnet_abi_version = 0;
    NativeShaderConfig   shader_config = {};
    std::vector<uint8_t> elf_bytes;
    std::vector<uint8_t> reflection_bytes;
};

enum class CacheStatus : uint8_t {
    Ok                = 0,
    Miss              = 1,
    LegacyVersionMiss = 2, /* Graceful miss/invalidation on legacy GRBA v1/v2 archives */
    CorruptDigest     = 3,
    CorruptFormat     = 4,
    KeyMismatch       = 5,
    SymlinkRefused    = 6,
    IoError           = 7,
    InvalidArg        = 8,
};

/*
 * Decision 4 opt-in gate for persistent runtime disk pipeline cache:
 * - Default OFF until live RX 9060 XT verification passes.
 * - Requires exact GARNET_NATIVE_DISK_CACHE="1".
 * - WindowServer is always disabled.
 */
bool native_disk_cache_enabled(const char *env_override = nullptr);
bool native_disk_cache_ready(bool is_windowserver, const char *env_override = nullptr);

struct ComputeLinkedTargetKey {
    const uint8_t                     *bitcode = nullptr;
    size_t                             bitcode_size = 0u;
    std::string                        entry_name;
    std::string                        link_name;
    std::vector<FunctionConstantEntry> func_constants;
};

/*
 * Fold compute pipeline descriptor flags and optional linked-function targets
 * onto a base ISA cache key. When linked inputs are all empty, the output is
 * byte-identical to the legacy "GARNET-GRBA-V3-CS-DESC" descriptor digest.
 */
Sha256Digest derive_compute_descriptor_cache_key(
    const Sha256Digest &base_key,
    bool support_icb,
    bool thread_group_size_is_multiple,
    uint64_t max_call_stack_depth,
    const std::vector<std::string> &linked_names = {},
    const std::unordered_map<std::string, std::vector<std::string>> &linked_groups = {},
    const std::vector<ComputeLinkedTargetKey> &external_targets = {});

/*
 * Derive a domain-separated SHA-256 key for a specialized compute variant so
 * distinct local_size, partial, dynamic_wg, or rt_sidecar settings never alias.
 */
Sha256Digest derive_compute_variant_cache_key(const Sha256Digest &base_key,
                                              const uint32_t local_size[3],
                                              bool partial,
                                              bool dynamic_wg,
                                              bool rt_sidecar);

/* True if errno from fsync() is a Seatbelt/sandbox restriction treated as non-fatal. */
bool is_seatbelt_nonfatal_fsync_errno(int err);

/* Resolve sandbox-safe persistent disk cache root directory:
 *   1. env_override_dir (GARNET_NATIVE_DISK_CACHE_DIR, must be absolute)
 *   2. darwin_user_cache_dir (_CS_DARWIN_USER_CACHE_DIR) + "/org.garnet.metal.native"
 *   3. fallback_caches_dir + "/org.garnet.metal.native" (must be absolute)
 * Rejects empty or relative paths fail-closed. */
std::string resolve_native_disk_cache_root(const char *env_override_dir,
                                           const char *darwin_user_cache_dir,
                                           const char *fallback_caches_dir);

/* Resolve read-only NMAIRPK1 shader pack path (env override > bundle default).
 * Rejects empty or relative paths fail-closed. */
std::string resolve_nmairpk1_pack_path(const char *env_override_path,
                                       const char *bundle_default_path);

/* Policy & path resolution for the read-only system PSO prewarm cache tier:
 * - Enabled by default; disabled when GARNET_SKIP_SHADER_PREWARM == "1".
 * - Directory defaults to /Library/Application Support/Garnet/cache/pso-prewarm,
 *   overridable via GARNET_PSO_PREWARM_DIR (must be absolute; relative overrides fail closed). */
bool pso_prewarm_cache_enabled(const char *skip_env_override = nullptr);
bool pso_prewarm_write_enabled(const char *write_env_override = nullptr);
std::string resolve_pso_prewarm_dir(const char *env_override_dir = nullptr,
                                    const char *default_dir = kDefaultPsoPrewarmDir);

/* GPU + compiler + ABI identity bound into every "GRBA" v4 prewarm cache entry
 * so Navi 44 / Navi 48 or version-mismatched entries always fail closed. */
struct PrewarmCacheIdentity {
    uint32_t     family               = 0u;
    uint32_t     chip_rev             = 0u;
    uint32_t     gfx_level            = 0u;
    uint32_t     garnet_abi_version   = 0u;
    Sha256Digest compiler_info_digest = {};

    bool operator==(const PrewarmCacheIdentity &o) const {
        return family == o.family &&
               chip_rev == o.chip_rev &&
               gfx_level == o.gfx_level &&
               garnet_abi_version == o.garnet_abi_version &&
               compiler_info_digest == o.compiler_info_digest;
    }
    bool operator!=(const PrewarmCacheIdentity &o) const { return !(*this == o); }
};

/* Additional render pipeline state affecting ISA/register selection beyond base RenderKeyInput. */
struct RenderVariantFlags {
    uint32_t input_primitive_topology = 0u;
    bool     rasterization_enabled    = true;
    uint32_t depth_clip_mode          = 0u;
    bool     dual_source_blend        = false;
    bool     fdcc_enabled             = false;
    bool     nggc_enabled             = false;
    uint32_t max_vertex_amp_count     = 1u;
};

/* Fold domain-separated render state flags onto a canonical binary-archive render key. */
Sha256Digest derive_render_variant_cache_key(const Sha256Digest &base_render_key,
                                             const RenderVariantFlags &flags);

/* Canonical key input for Mesh / Object+Mesh+Fragment pipelines. */
struct MeshCacheColorKey {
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

struct MeshPipelineCacheKeyInput {
    bool                               has_object = false;
    const uint8_t                     *obj_bitcode = nullptr;
    size_t                             obj_bitcode_size = 0u;
    std::string                        obj_entry_name;
    std::vector<FunctionConstantEntry> obj_func_constants;
    const uint8_t                     *mesh_bitcode = nullptr;
    size_t                             mesh_bitcode_size = 0u;
    std::string                        mesh_entry_name;
    std::vector<FunctionConstantEntry> mesh_func_constants;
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
    uint32_t                           payload_memory_length = 0u;
    uint32_t                           max_total_threads_per_object_tg = 0u;
    uint32_t                           max_total_threads_per_mesh_tg = 0u;
    uint32_t                           max_object_output_groups = 0u;
    uint32_t                           draw_sizes[37] = {}; /* mesh::MeshDrawSizes; 0 = default */
    MeshCacheColorKey                  colors[8] = {};
    uint32_t                           gfx_level = 0u;
    Sha256Digest                       compiler_info_digest = {};
    std::string                        mesa_commit;
    uint32_t                           garnet_abi_version = 1u;
};

Sha256Digest compute_mesh_pipeline_cache_key(const MeshPipelineCacheKeyInput &in);

/* Full-fidelity wire payload for Mesh / Object+Mesh+Fragment GRBA v3 cache entries. */
inline constexpr char     kMeshCacheMagic[8]   = {'G', 'M', 'M', 'E', 'S', 'H', '0', '1'};
inline constexpr uint32_t kMeshCacheVersion    = 3u;

struct MeshCachePsoRegs {
    uint32_t gs_rsrc1 = 0u, gs_rsrc2 = 0u, gs_rsrc3 = 0u, gs_rsrc4 = 0u;
    uint32_t ps_rsrc1 = 0u, ps_rsrc2 = 0u, ps_rsrc3 = 0u, ps_rsrc4 = 0u;
    uint8_t  gs_wave32 = 0u;
    uint8_t  ps_wave32 = 0u;
    uint32_t spi_gs_out_config_ps = 0u;
    uint32_t spi_shader_idx_format = 0u;
    uint32_t spi_shader_pos_format = 0u;
    uint32_t spi_shader_z_format = 0u;
    uint32_t spi_shader_col_format = 0u;
    uint32_t spi_ps_input_ena = 0u;
    uint32_t spi_ps_input_addr = 0u;
    uint32_t spi_ps_in_control = 0u;
    uint32_t pa_cl_vs_out_cntl = 0u;
    uint32_t num_ps_inputs = 0u;
    uint32_t spi_ps_input_cntl[32] = {};
    uint32_t vgt_gs_instance_cnt = 0u;
    uint32_t vgt_primitiveid_en = 0u;
    uint32_t ge_cntl = 0u;
    uint32_t ge_ngg_subgrp_cntl = 0u;
    uint32_t ge_max_output_per_subgroup = 0u;
    uint32_t raster_samples = 1u;
    uint8_t  sample_shading = 0u;
    uint8_t  fs_uses_point_coord = 0u;
    uint8_t  vs_writes_point_size = 0u;
    uint8_t  prim_out_topology = 0u;
    uint16_t ps_flags = 0u; /* gm_native_gfx_pack_ps_flags */
    std::vector<uint32_t> mesh_code_dwords;
    std::vector<uint32_t> fs_code_dwords;
};

struct MeshCacheTaskShader {
    uint32_t rsrc1 = 0u, rsrc2 = 0u, rsrc3 = 0u;
    uint32_t scratch_bytes_per_wave = 0u;
    uint32_t threads[3] = {32u, 1u, 1u};
    uint8_t  wave32 = 1u;
    uint8_t  uses_stage_table = 0u;
    uint32_t payload_memory_length = 0u;
    uint32_t object_lds_bytes = 0u;
    uint32_t max_threads_per_object_tg = 0u;
    uint32_t object_exec_width = 32u;
    std::vector<std::array<uint32_t, 4>> inline_samplers;
    std::vector<uint32_t> code_dwords;
};

struct MeshPipelineCachePayload {
    uint8_t  has_object = 0u;
    uint8_t  has_fragment = 0u;
    uint8_t  has_pass1 = 0u;
    uint8_t  mesh_uses_stage_table = 0u;
    uint8_t  fs_uses_stage_table = 0u;
    uint8_t  fs_inline_count = 0u;
    uint8_t  fs_inline_slots[8] = {};
    uint8_t  alpha_to_coverage = 0u;
    uint8_t  alpha_to_one = 0u;
    uint8_t  fs_uses_discard = 0u;
    uint8_t  fs_writes_depth = 0u;
    uint8_t  fs_writes_stencil = 0u;
    uint8_t  needs_scratch_ring = 0u;
    uint32_t sample_count = 1u;
    uint32_t topology = 0u;
    uint32_t mesh_threads[3] = {32u, 1u, 1u};
    uint32_t max_output_verts = 0u;
    uint32_t max_output_prims = 0u;
    uint32_t mesh_lds_bytes = 0u;
    uint32_t max_scratch_bytes_per_wave = 0u;
    uint32_t max_threads_per_mesh_tg = 0u;
    uint32_t mesh_exec_width = 32u;
    MeshCacheColorKey blends[8] = {};
    std::vector<std::array<uint32_t, 4>> mesh_inline_samplers;
    std::vector<std::array<uint32_t, 4>> fs_inline_samplers;
    MeshCacheTaskShader task;
    MeshCachePsoRegs pass0;
    MeshCachePsoRegs pass1;
};

void encode_mesh_cache_payload(const MeshPipelineCachePayload &p, std::vector<uint8_t> &out);
bool decode_mesh_cache_payload(const uint8_t *data, size_t len, MeshPipelineCachePayload &out);

/* Serialize / deserialize "GRBA" v3 archive buffers directly in memory (zero mmap). */
CacheStatus serialize_grba_v3(const IsaCacheEntry &entry, std::vector<uint8_t> &out_bytes);
CacheStatus deserialize_grba_v3(const uint8_t *data,
                                size_t size,
                                const Sha256Digest *expected_key,
                                IsaCacheEntry &out_entry);

/* Serialize / deserialize "GRBA" v4 prewarm archive buffers binding family, chip_rev,
 * gfx_level, garnet_abi_version, compiler_info_digest, key, and full SHA-256 digest. */
CacheStatus serialize_grba_v4(const IsaCacheEntry &entry,
                              const PrewarmCacheIdentity &identity,
                              std::vector<uint8_t> &out_bytes);
CacheStatus deserialize_grba_v4(const uint8_t *data,
                                size_t size,
                                const Sha256Digest *expected_key,
                                const PrewarmCacheIdentity *expected_identity,
                                IsaCacheEntry &out_entry,
                                PrewarmCacheIdentity *out_identity = nullptr);

/*
 * System-wide read-only PSO prewarm disk cache ("GRBA" v4):
 * - Partitioned by (family, chip_rev, gfx_level, garnet_abi_version, compiler_info_digest,
 *   build_identity) under <root_dir>/grba-v4/<part_hex>/.
 * - Runtime apps open via init_readonly() and never mkdir/write/unlink/futimes.
 * - Prewarm tool populates via init_writable() using atomic O_CREAT|O_EXCL|O_NOFOLLOW + rename.
 * - Refuses symlinks and rejects cross-GPU, version-mismatched, or corrupt entries fail-closed.
 */
class PrewarmPsoDiskCache {
public:
    PrewarmPsoDiskCache() = default;
    ~PrewarmPsoDiskCache() = default;

    bool init_readonly(const std::string &root_dir,
                       const PrewarmCacheIdentity &identity,
                       const std::string &build_identity,
                       std::string &out_error);

    bool init_writable(const std::string &root_dir,
                       const PrewarmCacheIdentity &identity,
                       const std::string &build_identity,
                       std::string &out_error);

    bool is_initialized() const { return initialized_; }
    bool is_writable() const { return writable_; }
    const std::string &partition_dir() const { return partition_dir_; }
    const PrewarmCacheIdentity &identity() const { return identity_; }
    std::string entry_path(const Sha256Digest &key) const;

    CacheStatus get(const Sha256Digest &key, IsaCacheEntry &out_entry) const;
    CacheStatus put(const IsaCacheEntry &entry, std::string *out_error = nullptr);

    void set_fsync_hook(int (*fn)(int fd)) { fsync_fn_ = fn; }

private:
    bool initialized_ = false;
    bool writable_ = false;
    std::string root_dir_;
    std::string part_hex_;
    std::string partition_dir_;
    PrewarmCacheIdentity identity_ = {};
    std::atomic<uint64_t> tmp_nonce_{0};
    int (*fsync_fn_)(int fd) = nullptr;
};

/*
 * Hardened atomic disk ISA cache ("GRBA" v3):
 * - Partitions cache files by bundle_id + codesign_identity SHA-256 subdirectory.
 * - Writes atomically via O_CREAT|O_EXCL|O_NOFOLLOW + write() + non-fatal fsync() + rename().
 * - Reads strictly via O_RDONLY|O_NOFOLLOW + read() (NEVER mmap writable files) with
 *   full SHA-256 integrity verification.
 * - Gracefully misses and optionally unlinks legacy "GRBA" v2 archives.
 * - Bounds the size of all partitions together; the least recently used entries go first.
 */
inline constexpr uint64_t kDiskCacheMaxBytes = 512ull * 1024ull * 1024ull;

/* Partition identity of the running driver build: the Mach-O UUID of the image that holds this code
 * and every environment variable that changes generated machine code. Empty when the image has no
 * UUID; the disk cache must not be used then, because entries of another build could be served. */
std::string native_disk_cache_build_identity();

class NativeIsaDiskCache {
public:
    NativeIsaDiskCache() = default;
    ~NativeIsaDiskCache() = default;

    bool init(const std::string &root_dir,
              const std::string &bundle_id,
              const std::string &codesign_identity,
              std::string &out_error);

    bool is_initialized() const { return initialized_; }
    const std::string &partition_dir() const { return partition_dir_; }
    std::string entry_path(const Sha256Digest &key) const;

    CacheStatus put(const IsaCacheEntry &entry, std::string *out_error = nullptr);
    CacheStatus get(const Sha256Digest &key,
                    IsaCacheEntry &out_entry,
                    bool invalidate_legacy = true);

    /* Attach an optional read-only system prewarm cache fallback tier consulted
     * only when the writable user cache misses (user cache always wins on hit). */
    void attach_readonly_prewarm(const PrewarmPsoDiskCache *prewarm) {
        readonly_prewarm_ = prewarm;
    }
    const PrewarmPsoDiskCache *readonly_prewarm() const { return readonly_prewarm_; }

    /* Optional fsync hook for testing Seatbelt EPERM/ENOTSUP non-fatal handling. */
    void set_fsync_hook(int (*fn)(int fd)) { fsync_fn_ = fn; }

    void set_size_limit(uint64_t bytes) { max_bytes_ = bytes; }
    /* Removes the oldest entries until all partitions fit in four fifths of the limit. */
    void trim();

private:
    bool initialized_ = false;
    std::string root_dir_;
    std::string part_hex_;
    std::string partition_dir_;
    std::atomic<uint64_t> tmp_nonce_{0};
    int (*fsync_fn_)(int fd) = nullptr;
    const PrewarmPsoDiskCache *readonly_prewarm_ = nullptr;
    uint64_t max_bytes_ = kDiskCacheMaxBytes;
    uint64_t written_since_trim_ = 0;
    bool trimmed_ = false;
};

/* ---- Background gm_pretranslate worker pool with atomic foreground preemption ---- */

/* Policy helper: default-ON for apps, OFF for WindowServer, sandboxed daemons, or GARNET_PRETRANSLATE=0. */
bool pretranslate_should_enable(bool is_windowserver,
                                bool is_sandboxed,
                                const char *env_override = nullptr);

inline constexpr const char *kNativePretranslateEnvVar = "GARNET_NATIVE_PRETRANSLATE";

/* Strict default-OFF gate for pure-native background pretranslation:
 * - Default false.
 * - WindowServer and sandboxed processes always false.
 * - Enabled only when non-WS, non-sandboxed, and GARNET_NATIVE_PRETRANSLATE == "1". */
inline bool native_pretranslate_ready(bool is_windowserver,
                                      bool is_sandboxed,
                                      const char *env_override) {
    if (is_windowserver || is_sandboxed || !env_override) {
        return false;
    }
    return (env_override[0] == '1' && env_override[1] == '\0');
}

enum class PretranslateState : uint8_t {
    Queued  = 0,
    Running = 1,
    Done    = 2,
};

enum class PretranslateEnqueueRc : uint8_t {
    Ok       = 0,
    Duplicate = 1,
    Full     = 2,
    Disabled = 3,
    Invalid  = 4,
};

enum class PretranslateFgRc : uint8_t {
    Hit        = 0, /* Already DONE */
    Stolen     = 1, /* Was QUEUED; stolen and run immediately on foreground */
    Joined     = 2, /* Was RUNNING; joined condvar with zero duplicate compile */
    Translated = 3, /* Not in queue; compiled on foreground */
    Miss       = 4, /* Pool stopped / invalid */
};

struct PretranslateStats {
    uint64_t enqueued          = 0;
    uint64_t dedup_hits        = 0;
    uint64_t backpressure_drops = 0;
    uint64_t bg_completed      = 0;
    uint64_t bg_canceled       = 0;
    uint64_t fg_hits           = 0;
    uint64_t fg_steals         = 0;
    uint64_t fg_joins          = 0;
    uint64_t fg_translated     = 0;
    uint64_t fg_preempt_pauses = 0;
};

using PretranslateWorkFn = std::function<int(const std::string &key_hex,
                                             const std::vector<uint8_t> &payload,
                                             std::string &out_error)>;

class NativePretranslatePool {
public:
    class ScopedForegroundPreempt {
    public:
        explicit ScopedForegroundPreempt(NativePretranslatePool *pool) : pool_(pool) {
            if (pool_)
                pool_->foreground_begin();
        }
        ~ScopedForegroundPreempt() {
            if (pool_)
                pool_->foreground_end();
        }
        ScopedForegroundPreempt(const ScopedForegroundPreempt &) = delete;
        ScopedForegroundPreempt &operator=(const ScopedForegroundPreempt &) = delete;

    private:
        NativePretranslatePool *pool_ = nullptr;
    };

    NativePretranslatePool() = default;
    ~NativePretranslatePool() { shutdown(); }

    NativePretranslatePool(const NativePretranslatePool &) = delete;
    NativePretranslatePool &operator=(const NativePretranslatePool &) = delete;

    /* Lazy-start init: spawns 0 worker threads until the first valid enqueue(). */
    inline bool init(bool enabled,
                     uint32_t worker_count,
                     uint32_t max_queued,
                     PretranslateWorkFn work_fn) {
        shutdown();
        if (!work_fn)
            return false;

        std::lock_guard<std::mutex> lock(mu_);
        enabled_ = enabled;
        stopping_ = false;
        max_queued_ = max_queued ? max_queued : 128u;
        target_worker_count_ = std::clamp(worker_count ? worker_count : 1u, 1u, 4u);
        work_fn_ = std::move(work_fn);
        table_.clear();
        fifo_.clear();
        stats_ = {};
        running_bg_ = 0u;
        fg_active_.store(0u, std::memory_order_release);
        initialized_ = true;
        return true;
    }

    inline void shutdown() {
        std::vector<std::thread> to_join;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (!initialized_)
                return;
            stopping_ = true;
            while (!fifo_.empty()) {
                const std::string k = std::move(fifo_.front());
                fifo_.pop_front();
                auto it = table_.find(k);
                if (it != table_.end() && it->second.state == PretranslateState::Queued) {
                    stats_.bg_canceled++;
                    table_.erase(it);
                }
            }
            to_join.swap(workers_);
        }
        work_cv_.notify_all();
        state_cv_.notify_all();

        for (auto &t : to_join) {
            if (t.joinable())
                t.join();
        }

        std::lock_guard<std::mutex> lock(mu_);
        table_.clear();
        fifo_.clear();
        initialized_ = false;
        enabled_ = false;
        stopping_ = false;
    }

    bool is_enabled() const { return enabled_; }
    size_t worker_thread_count() const {
        std::lock_guard<std::mutex> lock(mu_);
        return workers_.size();
    }
    uint32_t worker_count() const {
        std::lock_guard<std::mutex> lock(mu_);
        return (initialized_ && enabled_) ? target_worker_count_ : 0u;
    }
    uint32_t foreground_active_count() const {
        return fg_active_.load(std::memory_order_acquire);
    }

    inline void foreground_begin() {
        fg_active_.fetch_add(1u, std::memory_order_acq_rel);
    }
    inline void foreground_end() {
        const uint32_t prev = fg_active_.fetch_sub(1u, std::memory_order_acq_rel);
        if (prev == 1u) {
            std::lock_guard<std::mutex> lock(mu_);
            work_cv_.notify_all();
        }
    }

    inline PretranslateEnqueueRc enqueue(const Sha256Digest &key, std::vector<uint8_t> payload) {
        const std::string key_hex = digest_hex(key);
        std::lock_guard<std::mutex> lock(mu_);
        if (!initialized_ || stopping_ || !enabled_)
            return PretranslateEnqueueRc::Disabled;

        if (table_.find(key_hex) != table_.end()) {
            stats_.dedup_hits++;
            return PretranslateEnqueueRc::Duplicate;
        }
        if (fifo_.size() >= max_queued_) {
            stats_.backpressure_drops++;
            return PretranslateEnqueueRc::Full;
        }

        ensure_workers_started_locked();

        Job job;
        job.key_hex = key_hex;
        job.state = PretranslateState::Queued;
        job.payload = std::move(payload);
        table_.emplace(key_hex, std::move(job));
        fifo_.push_back(key_hex);
        stats_.enqueued++;
        work_cv_.notify_one();
        return PretranslateEnqueueRc::Ok;
    }

    inline PretranslateFgRc acquire_foreground(const Sha256Digest &key,
                                               const std::vector<uint8_t> &fallback_payload,
                                               int &out_work_rc,
                                               std::string &out_error) {
        out_work_rc = 0;
        out_error.clear();

        ScopedForegroundPreempt preempt(this);
        const std::string key_hex = digest_hex(key);

        std::vector<uint8_t> work_payload;
        PretranslateFgRc result_kind = PretranslateFgRc::Miss;

        {
            std::unique_lock<std::mutex> lock(mu_);
            if (!initialized_ || stopping_)
                return PretranslateFgRc::Miss;

            auto it = table_.find(key_hex);
            if (it != table_.end()) {
                if (it->second.state == PretranslateState::Done) {
                    out_work_rc = it->second.rc;
                    out_error = it->second.error;
                    stats_.fg_hits++;
                    return PretranslateFgRc::Hit;
                }
                if (it->second.state == PretranslateState::Running) {
                    stats_.fg_joins++;
                    state_cv_.wait(lock, [&] {
                        auto cur = table_.find(key_hex);
                        return stopping_ || cur == table_.end() ||
                               cur->second.state == PretranslateState::Done;
                    });
                    auto cur = table_.find(key_hex);
                    if (cur != table_.end() && cur->second.state == PretranslateState::Done) {
                        out_work_rc = cur->second.rc;
                        out_error = cur->second.error;
                        return PretranslateFgRc::Joined;
                    }
                    return PretranslateFgRc::Miss;
                }
                it->second.state = PretranslateState::Running;
                const auto fifo_it = std::find(fifo_.begin(), fifo_.end(), key_hex);
                if (fifo_it != fifo_.end())
                    fifo_.erase(fifo_it);
                work_payload = std::move(it->second.payload);
                stats_.fg_steals++;
                result_kind = PretranslateFgRc::Stolen;
            } else {
                Job job;
                job.key_hex = key_hex;
                job.state = PretranslateState::Running;
                table_.emplace(key_hex, std::move(job));
                work_payload = fallback_payload;
                stats_.fg_translated++;
                result_kind = PretranslateFgRc::Translated;
            }
        }

        std::string err;
        const int rc = work_fn_(key_hex, work_payload, err);

        {
            std::lock_guard<std::mutex> lock(mu_);
            auto it = table_.find(key_hex);
            if (it != table_.end()) {
                it->second.state = PretranslateState::Done;
                it->second.rc = rc;
                it->second.error = err;
                it->second.payload.clear();
            }
        }
        state_cv_.notify_all();

        out_work_rc = rc;
        out_error = std::move(err);
        return result_kind;
    }

    inline void wait_idle() {
        std::unique_lock<std::mutex> lock(mu_);
        state_cv_.wait(lock, [&] {
            if (stopping_)
                return true;
            if (running_bg_ > 0u)
                return false;
            for (const auto &k : fifo_) {
                auto it = table_.find(k);
                if (it != table_.end() && it->second.state == PretranslateState::Queued)
                    return false;
            }
            return true;
        });
    }

    inline PretranslateStats stats() const {
        std::lock_guard<std::mutex> lock(mu_);
        return stats_;
    }

private:
    struct Job {
        std::string key_hex;
        PretranslateState state = PretranslateState::Queued;
        std::vector<uint8_t> payload;
        int rc = 0;
        std::string error;
    };

    static inline std::string digest_hex(const Sha256Digest &d) {
        static constexpr char kHex[] = "0123456789abcdef";
        std::string out(64u, '0');
        for (size_t i = 0u; i < 32u; ++i) {
            out[i * 2u] = kHex[(d[i] >> 4u) & 0xFu];
            out[i * 2u + 1u] = kHex[d[i] & 0xFu];
        }
        return out;
    }

    inline void ensure_workers_started_locked() {
        if (!workers_.empty() || !enabled_ || stopping_) {
            return;
        }
        workers_.reserve(target_worker_count_);
        for (uint32_t i = 0u; i < target_worker_count_; ++i) {
            workers_.emplace_back(&NativePretranslatePool::worker_loop, this);
        }
    }

    inline void worker_loop() {
        while (true) {
            std::string key_hex;
            std::vector<uint8_t> payload;

            {
                std::unique_lock<std::mutex> lock(mu_);
                while (!stopping_) {
                    if (fifo_.empty()) {
                        work_cv_.wait(lock);
                        continue;
                    }
                    if (fg_active_.load(std::memory_order_acquire) > 0u) {
                        stats_.fg_preempt_pauses++;
                        work_cv_.wait(lock, [&] {
                            return stopping_ || fg_active_.load(std::memory_order_acquire) == 0u;
                        });
                        continue;
                    }

                    key_hex = std::move(fifo_.front());
                    fifo_.pop_front();
                    auto it = table_.find(key_hex);
                    if (it == table_.end() || it->second.state != PretranslateState::Queued) {
                        key_hex.clear();
                        continue;
                    }
                    it->second.state = PretranslateState::Running;
                    payload = std::move(it->second.payload);
                    ++running_bg_;
                    break;
                }
                if (stopping_)
                    return;
            }

            std::string err;
            const int rc = work_fn_(key_hex, payload, err);

            {
                std::lock_guard<std::mutex> lock(mu_);
                auto it = table_.find(key_hex);
                if (it != table_.end()) {
                    it->second.state = PretranslateState::Done;
                    it->second.rc = rc;
                    it->second.error = std::move(err);
                    it->second.payload.clear();
                }
                stats_.bg_completed++;
                --running_bg_;
            }
            state_cv_.notify_all();
        }
    }

    mutable std::mutex mu_;
    std::condition_variable work_cv_;
    std::condition_variable state_cv_;
    std::atomic<uint32_t> fg_active_{0};
    bool initialized_ = false;
    bool enabled_     = false;
    bool stopping_    = false;
    uint32_t target_worker_count_ = 1u;
    uint32_t max_queued_ = 128u;
    uint32_t running_bg_ = 0u;
    PretranslateWorkFn work_fn_;
    std::vector<std::thread> workers_;
    std::unordered_map<std::string, Job> table_;
    std::deque<std::string> fifo_;
    PretranslateStats stats_ = {};
};

/* Bounded thread-safe in-memory LRU cache for serialized compiled PSO blobs
 * (works in all processes including WindowServer where disk cache is disabled). */
class InMemPsoBlobCache {
public:
    explicit InMemPsoBlobCache(size_t capacity = 256u) : cap_(capacity ? capacity : 1u) {}

    bool get(const Sha256Digest &key, std::vector<uint8_t> &out_blob) {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = entries_.find(key_str(key));
        if (it == entries_.end()) {
            misses_.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }
        it->second.stamp = ++clock_;
        out_blob = it->second.blob;
        hits_.fetch_add(1ull, std::memory_order_relaxed);
        return true;
    }

    void put(const Sha256Digest &key, const std::vector<uint8_t> &blob) {
        if (blob.empty()) return;
        std::lock_guard<std::mutex> lock(mu_);
        const std::string k = key_str(key);
        auto it = entries_.find(k);
        if (it != entries_.end()) {
            it->second.blob = blob;
            it->second.stamp = ++clock_;
            return;
        }
        if (entries_.size() >= cap_) {
            auto victim = entries_.begin();
            for (auto iter = entries_.begin(); iter != entries_.end(); ++iter) {
                if (iter->second.stamp < victim->second.stamp) victim = iter;
            }
            if (victim != entries_.end()) entries_.erase(victim);
        }
        entries_.emplace(k, Entry{blob, ++clock_});
    }

    void clear() {
        std::lock_guard<std::mutex> lock(mu_);
        entries_.clear();
    }

    size_t size() const {
        std::lock_guard<std::mutex> lock(mu_);
        return entries_.size();
    }

    uint64_t hits() const { return hits_.load(std::memory_order_relaxed); }
    uint64_t misses() const { return misses_.load(std::memory_order_relaxed); }

private:
    struct Entry {
        std::vector<uint8_t> blob;
        uint64_t stamp = 0ull;
    };
    static std::string key_str(const Sha256Digest &d) {
        return std::string(reinterpret_cast<const char *>(d.data()), d.size());
    }
    mutable std::mutex mu_;
    size_t cap_ = 256u;
    uint64_t clock_ = 0ull;
    std::unordered_map<std::string, Entry> entries_;
    std::atomic<uint64_t> hits_{0ull};
    std::atomic<uint64_t> misses_{0ull};
};

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_CACHE_H */
