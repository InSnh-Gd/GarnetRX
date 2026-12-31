/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Minimal Mesa/NativeMetal-AMD/Darwin DRM stubs used ONLY by
 * test_native_runner_shutdown.cpp to compile the real
 * gm_native_compute_runner.cpp and gm_native_gfx_runner.cpp with
 * -DHAVE_AMDGPU_DARWIN=1 under ASan+UBSan on Linux.
 */
#ifndef GARNET_RUNNER_SHUTDOWN_STUBS_CORE_H
#define GARNET_RUNNER_SHUTDOWN_STUBS_CORE_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef __cplusplus
extern "C" {
#endif

enum amd_gfx_level { GFX10 = 10, GFX11 = 11, GFX12 = 12 };
enum radeon_family { CHIP_NAVI21 = 100, CHIP_GFX1200 = 120, CHIP_GFX1201 = 121 };

struct ac_compiler_info {
    bool has_desc_resource_level;
};

struct radeon_info {
    uint32_t drm_major;
    uint32_t drm_minor;
    bool is_virtio;
    enum amd_gfx_level gfx_level;
    enum radeon_family family;
    uint32_t chip_rev;
    uint32_t num_se;
    uint32_t max_se;
    uint32_t max_sa_per_se;
    uint32_t max_good_cu_per_sa;
    uint32_t max_good_cu_per_se;
    uint32_t num_cu;
    uint32_t max_render_backends;
    uint32_t pa_sc_tile_steering_override;
    uint32_t pfp_fw_version;
    bool discardable_allows_big_page;
    uint32_t scratch_wavesize_granularity_shift;
    uint32_t max_scratch_waves;
    uint32_t instr_prefetch_distance;
    char marketing_name[64];
    struct ac_compiler_info compiler_info;
    uint64_t vram_size_kb;
    uint64_t vram_vis_size_kb;
    uint64_t max_heap_size_kb;
    uint32_t max_alignment;
    uint32_t pte_fragment_size;
    uint32_t gart_page_size;
    uint32_t num_rb_pipes;
    uint32_t num_tcc_blocks;
    bool has_dedicated_vram;
    bool all_vram_visible;
    uint64_t all_vram_visible_size_kb;
    uint32_t gb_addr_config;
    uint32_t clock_crystal_freq;
    bool gfx12_supports_dcc_write_compress_disable;
};

enum nir_lower_doubles_options {
    nir_lower_drcp  = (1 << 0),
    nir_lower_dsqrt = (1 << 1),
    nir_lower_drsq  = (1 << 2),
    nir_lower_ddiv  = (1 << 3),
};

struct nir_shader_compiler_options {
    int dummy;
    unsigned max_unroll_iterations;
    unsigned max_unroll_iterations_aggressive;
    enum nir_lower_doubles_options lower_doubles_options;
};

struct nir_shader {
    struct {
        struct {
            bool has_cooperative_matrix;
        } cs;
    } info;
};

struct ac_shader_config {
    uint32_t num_vgprs;
    uint32_t num_sgprs;
    uint32_t num_shared_vgprs;
    uint32_t spilled_vgprs;
    uint32_t spilled_sgprs;
    uint32_t float_mode;
    uint32_t lds_size;
    uint32_t scratch_bytes_per_wave;
    bool wgp_mode;
};

struct ac_drm_device {
    int tag;
    int freed_sentinel;
};

struct ac_drm_bo {
    void *abo;
};

typedef void *amdgpu_bo_handle;
typedef void *amdgpu_va_handle;

struct amdgpu_bo_alloc_request {
    uint64_t alloc_size;
    uint64_t phys_alignment;
    uint32_t preferred_heap;
    uint64_t flags;
};

enum amdgpu_bo_handle_type {
    amdgpu_bo_handle_type_kms = 1,
};

enum amdgpu_gpu_va_range {
    amdgpu_gpu_va_range_general = 0,
};

struct rdna4n_cs_ib {
    uint64_t va_start;
    uint32_t ib_bytes;
    uint32_t ip_type;
    uint32_t flags;
};

struct rdna4n_cs_timeline_out {
    uint64_t seqno;
};

#ifndef RDNA4N_TIMELINE_MAX_DEPS
#define RDNA4N_TIMELINE_MAX_DEPS 8u
#endif

struct rdna4n_timeline_dep {
    uint32_t handle;
    uint32_t flags;
    uint64_t value;
};

struct acd_cs_plan {
    uint32_t ctx_id;
    const struct rdna4n_cs_ib *ibs;
    uint32_t n_ibs;
    uint32_t ring_mask;
};

#define AMDGPU_GEM_DOMAIN_GTT 0x2u
#define AMDGPU_GEM_DOMAIN_VRAM 0x4u
#define AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED (1u << 0)
#define AMDGPU_GEM_CREATE_NO_CPU_ACCESS       (1u << 1)
#define AMDGPU_GEM_CREATE_GFX12_DCC           (1u << 16)
#define AMDGPU_VM_PAGE_READABLE (1ull << 1)
#define AMDGPU_VM_PAGE_WRITEABLE (1ull << 2)
#define AMDGPU_VM_PAGE_EXECUTABLE (1ull << 3)
#define AMDGPU_VM_MTYPE_NC (0ull << 5)
#define AMDGPU_VM_MTYPE_UC (1ull << 5)
#define AMDGPU_VA_OP_MAP 1u
#define AMDGPU_VA_OP_UNMAP 2u
#define AMDGPU_VA_OP_REPLACE 4u
#define AMDGPU_CTX_PRIORITY_NORMAL 0
#define AMDGPU_HW_IP_GFX 0u
#define AMDGPU_HW_IP_COMPUTE 1u
#define AMDGPU_HW_IP_DMA 2u
#define ACD_RING_GFX 0u
#define ACD_RING_COMPUTE 1u
#define ACD_RING_SDMA 2u
#define AMDGPU_CHUNK_ID_IB 0x01u

struct drm_amdgpu_cs_chunk_ib {
    uint32_t _pad;
    uint32_t flags;
    uint64_t va_start;
    uint32_t ib_bytes;
    uint32_t ip_type;
    uint32_t ip_instance;
    uint32_t ring;
};

struct drm_amdgpu_cs_chunk {
    uint32_t chunk_id;
    uint32_t length_dw;
    uint64_t chunk_data;
};

uint32_t ac_get_compute_resource_limits(const struct radeon_info *info,
                                        uint32_t waves_per_threadgroup,
                                        uint32_t max_waves_per_sh);
int ac_drm_cs_submit_raw2(struct ac_drm_device *dev, uint32_t ctx_id,
                          uint32_t bo_list_handle, int num_chunks,
                          struct drm_amdgpu_cs_chunk *chunks, uint64_t *seqno);
int ac_drm_cs_query_fence_status(struct ac_drm_device *dev, uint32_t ctx_id,
                                 uint32_t ip_type, uint32_t ip_instance, uint32_t ring,
                                 uint64_t fence, uint64_t timeout_ns, uint64_t flags,
                                 uint32_t *expired);

void glsl_type_singleton_init_or_ref(void);
void glsl_type_singleton_decref(void);
void ralloc_free(void *ptr);

int ac_drm_device_initialize(int fd, bool is_virtio,
                             uint32_t *major_version, uint32_t *minor_version,
                             struct ac_drm_device **dev);
void ac_drm_device_deinitialize(struct ac_drm_device *dev);
bool ac_query_gpu_info(int fd, void *dev_p, struct radeon_info *info,
                       bool require_pci_bus_info, bool compiler_compat_mode);
void ac_nir_set_options(const struct ac_compiler_info *info, bool merge_vec,
                        struct nir_shader_compiler_options *options);
void ac_get_scratch_tmpring_size(const struct radeon_info *info,
                                 uint32_t max_scratch_waves,
                                 uint32_t bytes_per_wave,
                                 uint32_t *out_tmpring_size);
void ac_build_attr_ring_descriptor(enum amd_gfx_level gfx_level,
                                   bool has_desc_resource_level,
                                   uint64_t va,
                                   uint32_t size,
                                   uint32_t offset,
                                   uint32_t desc[4]);
void ac_build_raw_buffer_descriptor(enum amd_gfx_level gfx_level,
                                    bool has_desc_resource_level,
                                    uint64_t va,
                                    uint64_t size,
                                    uint32_t desc[4]);

int ac_drm_cs_ctx_create2(struct ac_drm_device *dev, uint32_t priority, uint32_t *ctx_id);
int ac_drm_cs_ctx_free(struct ac_drm_device *dev, uint32_t ctx_id);

int ac_drm_bo_alloc(struct ac_drm_device *dev, struct amdgpu_bo_alloc_request *req,
                    struct ac_drm_bo *buf_handle);
int ac_drm_bo_free(struct ac_drm_device *dev, struct ac_drm_bo buf_handle);
int ac_drm_bo_export(struct ac_drm_device *dev, struct ac_drm_bo buf_handle,
                     enum amdgpu_bo_handle_type type, uint32_t *shared_handle);
bool ac_drm_darwin_has_vm_prt(struct ac_drm_device *);
bool ac_drm_darwin_has_sdma_timeline(struct ac_drm_device *dev);
enum { ACD_KEXT_RING_COMPUTE, ACD_KEXT_RING_SDMA, ACD_KEXT_RING_GFX };
struct acd_kext;
int acd_kext_set_service_class(const char *cls);
inline int ac_drm_darwin_bo_import_handle(struct ac_drm_device *, uint32_t, uint64_t,
                                          struct ac_drm_bo *) {
    return -1;
}
inline int acd_kext_call(struct acd_kext *, uint32_t,
                         const uint64_t *, uint32_t,
                         const void *, size_t,
                         uint64_t *, uint32_t *,
                         void *, size_t *) {
    return -1;
}
inline int acd_kext_bo_free(struct acd_kext *, uint32_t) { return 0; }
inline bool acd_kext_has_seqno_ro_page(struct acd_kext *) { return false; }
inline uint64_t acd_kext_peek_retired(struct acd_kext *, int) { return 0; }
inline bool acd_kext_has_timestamp(struct acd_kext *) { return false; }
inline int acd_kext_query_timestamp(struct acd_kext *, uint64_t *) { return -1; }
int ac_drm_va_range_alloc(struct ac_drm_device *dev, enum amdgpu_gpu_va_range va_range_type,
                          uint64_t size, uint64_t va_base_alignment, uint64_t va_base_required,
                          uint64_t *va_base_allocated, amdgpu_va_handle *va_range_handle,
                          uint64_t flags);
int ac_drm_va_range_free(amdgpu_va_handle va_range_handle);
int ac_drm_bo_va_op_raw(struct ac_drm_device *dev, uint32_t bo, uint64_t offset,
                        uint64_t size, uint64_t addr, uint64_t flags, uint32_t ops);
int ac_drm_bo_cpu_map(struct ac_drm_device *dev, struct ac_drm_bo bo, void **cpu);
int ac_drm_bo_cpu_unmap(struct ac_drm_device *dev, struct ac_drm_bo bo);
bool ac_drm_darwin_has_userptr(struct ac_drm_device *dev);
int ac_drm_create_bo_from_user_mem(struct ac_drm_device *dev, void *cpu,
                                   uint64_t size, struct ac_drm_bo *bo);
int ac_drm_darwin_submit_pm4_timeline(struct ac_drm_device *dev,
                                      const struct acd_cs_plan *plan,
                                      const struct rdna4n_timeline_dep *waits, uint32_t num_waits,
                                      const struct rdna4n_timeline_dep *signals, uint32_t num_signals,
                                      uint64_t timeout_ns, struct rdna4n_cs_timeline_out *out);
int ac_drm_darwin_submit_pm4_gang_timeline(struct ac_drm_device *dev,
                                           const struct acd_cs_plan *plan,
                                           const struct rdna4n_timeline_dep *waits, uint32_t num_waits,
                                           const struct rdna4n_timeline_dep *signals, uint32_t num_signals,
                                           uint64_t timeout_ns, struct rdna4n_cs_timeline_out *out,
                                           uint64_t *out_comp_seqno);
int ac_drm_darwin_wait_seqno(struct ac_drm_device *dev, uint64_t seqno,
                             uint64_t timeout_ns, bool *busy);
uint64_t ac_drm_darwin_peek_retired_seqno(struct ac_drm_device *dev, uint32_t hw_ip_type);

void nir_lower_vars_to_scratch(struct nir_shader *s, int a, int (*b)(void *), int (*c)(void *));
void ac_nir_lower_indirect_derefs(struct nir_shader *s);
void nir_lower_vars_to_ssa(struct nir_shader *s);
struct nir_lower_idiv_options { bool allow_fp16; };
void nir_lower_idiv(struct nir_shader *s, const struct nir_lower_idiv_options *opts);
void nir_opt_dce(struct nir_shader *s);
int glsl_get_natural_size_align_bytes(void *t);
#define NIR_PASS(progress, nir, pass, ...) pass(nir, ##__VA_ARGS__)

#ifdef __cplusplus
} // extern "C"

struct gm_gfx12_rt_lower_options {
    bool allow_multi_level = false;
    uint32_t max_mlas_levels = 1u;
};

struct gm_aco_compute_compile_options {
    enum radeon_family family = CHIP_GFX1200;
    bool requires_simdgroup_32 = false;
    bool gfx12_cs_divergent_wave32 = false;
    bool gfx12_cs_private_stack_opt = true;
    bool partial_threadgroups = false;
    bool serves_any_grid = false;
    bool dynamic_workgroup_size = false;
    bool fold_indirect_grid = false;
    bool enable_inline_buffer_sgprs = true;
    uint32_t max_workgroup_size = 0u;
    gm_gfx12_rt_lower_options rt_opts = {};
    bool record_asm = true;
    bool record_ir = false;
};

struct gm_aco_compiled_shader {
    bool ok = false;
    std::string error;
    std::vector<uint32_t> code;
    uint32_t exec_size = 0;
    uint32_t wave_size = 64;
    struct ac_shader_config config = {};
    uint32_t num_user_sgprs = 4;
    uint32_t inline_buffer_mask = 0;
    bool uses_tg_size_sgpr = false;
    uint32_t tgid_xyz_mask = 0x7u;
    uint32_t tidig_comp_cnt = 2u;
    bool uses_buffer_lengths = false;
    bool uses_grid_tiles = false;
    bool partition_oblivious = false;
    bool folded_indirect_grid = false;
    uint32_t lowered_workgroup_size[3] = {0, 0, 0};
    bool uses_tier2_heap = false;
    bool reads_memory_pointers = false;
    bool writes_memory_pointers = false;
    std::string disasm;
};

void gm_mesa_cleanup_air_nir(nir_shader *nir);
inline bool gm_mesa_prefers_one_variant(nir_shader *) { return false; }
gm_aco_compiled_shader gm_mesa_compile_compute_nir_gfx12(
    nir_shader *nir,
    const struct radeon_info *rad_info,
    const gm_aco_compute_compile_options &opts);
nir_shader *gm_mesa_deserialize_nir(const uint8_t *bytes,
                                    size_t len,
                                    const nir_shader_compiler_options *nir_opts,
                                    std::string &out_error);
struct gm_meta_compile_options {
    bool record_asm = false;
    bool record_ir = false;
};
gm_aco_compiled_shader gm_meta_compile_buffer_copy(enum radeon_family family,
                                                   const gm_meta_compile_options &opts);
gm_aco_compiled_shader gm_meta_compile_buffer_fill(enum radeon_family family,
                                                   const gm_meta_compile_options &opts);
gm_aco_compiled_shader gm_meta_compile_icb_expand_compute(enum radeon_family family,
                                                          const gm_meta_compile_options &opts);
gm_aco_compiled_shader gm_meta_compile_icb_expand_draw(enum radeon_family family,
                                                       const gm_meta_compile_options &opts);
nir_shader *gm_nir_build_meta_buffer_copy(const nir_shader_compiler_options *nir_opts);

enum NmVertexFormat : uint8_t { NM_VTX_FMT_INVALID = 0 };

namespace nm::air {
enum NmAirStatus { NM_AIR_OK = 0 };
struct AirEntryPointMeta { std::string func_name; };
struct AirFunction { std::string name; bool is_declaration = true; };
struct AirModule { std::vector<AirEntryPointMeta> entries; std::vector<AirFunction> functions; };
struct NmAirCompilerOptions {
    const nir_shader_compiler_options *nir_options = nullptr;
    uint32_t max_shared_memory_bytes = 65536u;
    uint32_t default_wave_size = 64u;
    uint32_t simdgroup_wave_size = 32u;
};
struct NmAirFuncConstBinding {
    uint32_t index = 0u;
    uint32_t type = 0u;
    uint32_t size = 0u;
    uint8_t data[32] = {};
};
struct NmAirLinkedFunctionTarget {
    std::shared_ptr<AirModule> module;
    std::string entry_name;
    std::unordered_map<uint32_t, NmAirFuncConstBinding> func_constants;
};
enum NmAirStageInputStep : uint8_t { NM_AIR_STAGE_INPUT_GRID_X = 5 };
struct NmAirStageInput {
    struct Attribute { uint32_t index, buffer_index, offset; NmVertexFormat format; };
    struct Layout { uint32_t buffer_index, stride, step_rate; NmAirStageInputStep step; bool dynamic_stride; };
    std::vector<Attribute> attributes;
    std::vector<Layout> layouts;
    uint32_t index_buffer_index = 0;
    bool index_u32 = false;
};
struct NmAirLoweringOptions {
    bool tier2_argbuf = false;
    bool partial_threadgroups = false;
    bool serves_any_grid = false;
    bool dynamic_workgroup_size = false;
    bool rt_vft_use_remap_table = false;
    bool rt_ift_use_remap_table = false;
    bool rt_allow_multi_level = false;
    uint32_t rt_max_instancing_levels = 1u;
    bool rt_enable_sidecar_curves_motion = false;
    uint32_t rt_sidecar_slot = UINT32_MAX;
    uint32_t local_size_override[3] = {0, 0, 0};
    std::unordered_map<uint32_t, NmAirFuncConstBinding> func_constants;
    std::unordered_map<std::string, NmAirLinkedFunctionTarget> linked_functions;
    std::unordered_map<std::string, std::vector<std::string>> linked_function_groups;
    std::unordered_map<uint32_t, std::vector<NmAirLinkedFunctionTarget>> visible_function_tables;
    std::unordered_map<uint32_t, std::vector<NmAirLinkedFunctionTarget>> intersection_function_tables;
    NmAirStageInput stage_input;
};
inline constexpr uint32_t kNmTexSlotBase = 32u, kNmSamplerSlotBase = 160u, kNmInlineSamplerSlotBase = 176u;
enum : uint32_t { NM_AIR_BIND_TEXTURE = 3, NM_AIR_BIND_SAMPLER = 4 };
struct NmAirBinding { uint32_t kind = 0, desc_set = 0, desc_slot = 0, access = 0, tex_dim = 0; };
struct NmAirInlineSamplerInfo { uint32_t desc_slot = 0; uint64_t raw_state[2] = {}; };
struct NmAirMpsConv2dProof {
    uint8_t eligible = 0u, conv_kind = 0u, epilogue = 0u, has_buf23 = 0u;
    uint8_t uses_2d_tiles = 0u, reads_fastdiv_hw = 0u, reads_in_dims = 0u, tile_n_shift = 0u;
    int8_t src_slot = -1, wt_slot = -1, out_slot = -1, bias_slot = -1, res_slot = -1;
    uint32_t buf23_min_bytes = 0u;
};
struct NmAirReflectionMeta {
    bool dynamic_threadgroup_table = false;
    bool uses_stage_input = false;
    bool uses_log = false;
    uint32_t imageblock_stride = 0u;
    uint32_t max_total_threads_per_threadgroup = 0u;
    bool requires_simdgroup_32 = false;
    bool rt_uses_multi_level = false;
    uint32_t rt_mlas_levels = 1u;
    std::vector<NmAirBinding> bindings;
    std::vector<NmAirInlineSamplerInfo> inline_samplers;
    NmAirMpsConv2dProof mps_conv2d = {};
};
struct NmAirNirOutput {
    NmAirStatus status = NM_AIR_OK;
    nir_shader *nir = nullptr;
    NmAirReflectionMeta meta = {};
    std::string error_detail;
};
struct MtlbFunctionEntry {
    std::string name;
    bool has_bitcode = false;
    const uint8_t *bitcode_ptr = nullptr;
    size_t bitcode_size = 0;
};
struct MtlbArchive {
    std::vector<MtlbFunctionEntry> functions;
    const MtlbFunctionEntry *find_function(const std::string &) const { return nullptr; }
};
bool unwrap_bitcode(const uint8_t *, size_t, const uint8_t *&, size_t &, std::string &);
bool parse_air_bitcode(const uint8_t *, size_t, AirModule &, std::string &);
bool parse_air_metadata(AirModule &, std::string &);
std::string extract_itanium_base_name(const std::string &);
NmAirNirOutput lower_air_to_nir(const NmAirCompilerOptions &, const AirModule &,
                                const AirEntryPointMeta &, const NmAirLoweringOptions &);
bool parse_mtlb(const uint8_t *, size_t, bool, MtlbArchive &, std::string &);
} // namespace nm::air

inline nm::air::NmAirCompilerOptions gm_mesa_make_amd_air_compiler_options(
    const nir_shader_compiler_options *nir_options) {
    nm::air::NmAirCompilerOptions opts{};
    opts.nir_options = nir_options;
    opts.max_shared_memory_bytes = 65536u;
    opts.default_wave_size = 64u;
    opts.simdgroup_wave_size = 32u;
    return opts;
}

enum gm_wmma_gemm_dtype {
    GM_WMMA_DTYPE_FP16 = 0,
    GM_WMMA_DTYPE_BF16 = 1,
    GM_WMMA_DTYPE_INT8 = 2,
    GM_WMMA_DTYPE_UINT8 = 3,
    GM_WMMA_DTYPE_FP8_E4M3 = 4,
    GM_WMMA_DTYPE_FP8_E5M2 = 5,
    GM_WMMA_DTYPE_FP32 = 6,
};
struct gm_mlx_wmma_nir_key {
    gm_wmma_gemm_dtype dtype = GM_WMMA_DTYPE_FP16;
    bool trans_a = false;
    bool trans_b = false;
    bool aligned_64x64x32 = false;
    bool tile_128x128 = false;
    bool output_fp32 = false;
    bool has_bias = false;
    bool apply_relu = false;
    bool accum_fp16 = false;
};
inline nir_shader *gm_meta_build_mlx_gemm_wmma_nir(const nir_shader_compiler_options *,
                                                   const gm_mlx_wmma_nir_key &) {
    return nullptr;
}
struct gm_mps_nhwc_conv2d_wmma_key {
    bool split_bf16 = true;
    uint32_t conv_path = 0u;
    uint32_t epilogue = 0u;
};
inline nir_shader *gm_meta_build_mps_nhwc_conv2d_wmma_nir(const nir_shader_compiler_options *,
                                                          const gm_mps_nhwc_conv2d_wmma_key &) {
    return nullptr;
}
struct gm_fsr3_stage_table_map {
    uint32_t sampled_image_slot_base = 32u;
    uint32_t storage_image_slot_base = 32u;
    uint32_t sampler_binding_base = 192u;
    uint32_t sampler_slot_base = 160u;
};
inline bool gm_mesa_lower_fsr3_nir_for_gfx12(nir_shader *,
                                             const gm_fsr3_stage_table_map & = {},
                                             std::string * = nullptr) {
    return false;
}
#endif

#endif
