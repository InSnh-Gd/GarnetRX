/*
 * garnet_m2vrt_bind.h - Unified metal2vulkan-runtime C11 ABI v2 shader/pipeline
 * binding, Set-1 bindless slot allocation, push-constant/argument-table packing,
 * and shader metadata reflection bridge for GarnetMetal.
 */
#ifndef GARNET_M2VRT_BIND_H
#define GARNET_M2VRT_BIND_H

#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "garnet_m2vrt.h"
#include "garnet_m2vrt_loader.h"
#include "core/gm_shader_cache.h"

/* ============================================================================
 * Runtime Feature Bits, Stage Interface & Descriptor Binding Plans
 * ============================================================================ */



#define RDNA4X_V4_ABI_VERSION                4u
#define RDNA4X_V4_WMMA_VERSION               2u
#define RDNA4X_V4_KEY_TAG                    GM_XLATE_V4_KEY_TAG
#define RDNA4X_V4_LIB_NAME                   GM_XLATE_V4_LIB_NAME
#define RDNA4X_V4_CACHE_SUB                  GM_XLATE_V4_CACHE_SUB
#define RDNA4X_V4_DEEP_TG_THRESHOLD          GM_XLATE_V4_DEEP_TG_THRESHOLD
#define RDNA4X_V4_SLOT_GUEST_BIAS            GM_XLATE_V4_SLOT_GUEST_BIAS
#define RDNA4X_V4_BICUBIC_TEXELS_UNBOUND     0x00D240F0u

#define RDNA4X_V4_STAGE_VERTEX               0u
#define RDNA4X_V4_STAGE_FRAGMENT             1u
#define RDNA4X_V4_STAGE_KERNEL               2u
#define RDNA4X_V4_STAGE_OBJECT               3u
#define RDNA4X_V4_STAGE_MESH                 4u

/* Set-1 bindless descriptor heap layout constants. */
#define RDNA4X_V4_HEAP_BINDING_SAMPLED_IMAGES     0u
#define RDNA4X_V4_HEAP_BINDING_STORAGE_IMAGES     1u
#define RDNA4X_V4_HEAP_BINDING_SAMPLERS_PLAIN     2u
#define RDNA4X_V4_HEAP_BINDING_SAMPLERS_COMPARE   3u
#define RDNA4X_V4_HEAP_BINDING_SAMPLERS_INTEGER   4u
#define RDNA4X_V4_HEAP_BINDING_UNIFORM_TEXEL_BUFS 5u
#define RDNA4X_V4_HEAP_BINDING_STORAGE_TEXEL_BUFS 6u
#define RDNA4X_V4_HEAP_BINDING_COUNT              7u

/* Feature flags matching GM2VRT_SHADER_FEAT_* (0..61). */
#define RDNA4X_V4_FEAT_BUFFER_DEVICE_ADDRESS         (UINT64_C(1) << 0)
#define RDNA4X_V4_FEAT_SHADER_INT64                  (UINT64_C(1) << 1)
#define RDNA4X_V4_FEAT_SHADER_FLOAT16                (UINT64_C(1) << 2)
#define RDNA4X_V4_FEAT_SHADER_INT16                  (UINT64_C(1) << 3)
#define RDNA4X_V4_FEAT_SHADER_INT8                   (UINT64_C(1) << 4)
#define RDNA4X_V4_FEAT_NULL_DESCRIPTOR               (UINT64_C(1) << 5)
#define RDNA4X_V4_FEAT_SCALAR_BLOCK_LAYOUT           (UINT64_C(1) << 6)
#define RDNA4X_V4_FEAT_SUBGROUP_SIZE_CONTROL         (UINT64_C(1) << 7)
#define RDNA4X_V4_FEAT_COMPUTE_FULL_SUBGROUPS        (UINT64_C(1) << 8)
#define RDNA4X_V4_FEAT_ZERO_INIT_WORKGROUP_MEM       (UINT64_C(1) << 9)
#define RDNA4X_V4_FEAT_PIPELINE_ROBUSTNESS           (UINT64_C(1) << 10)
#define RDNA4X_V4_FEAT_ROBUST_BUFFER_ACCESS2         (UINT64_C(1) << 11)
#define RDNA4X_V4_FEAT_ROBUST_BUFFER_UAB             (UINT64_C(1) << 12)
#define RDNA4X_V4_FEAT_ROBUST_IMAGE_ACCESS2          (UINT64_C(1) << 13)
#define RDNA4X_V4_FEAT_RAY_QUERY                     (UINT64_C(1) << 14)
#define RDNA4X_V4_FEAT_ACCEL_STRUCT                  (UINT64_C(1) << 15)
#define RDNA4X_V4_FEAT_MULTI_LEVEL_RT                (UINT64_C(1) << 16)
#define RDNA4X_V4_FEAT_MESH_SHADER                   (UINT64_C(1) << 17)
#define RDNA4X_V4_FEAT_TESSELLATION                  (UINT64_C(1) << 18)
#define RDNA4X_V4_FEAT_STORAGE_IMAGE_READ_WO         (UINT64_C(1) << 19)
#define RDNA4X_V4_FEAT_STORAGE_IMAGE_WRITE_WO        (UINT64_C(1) << 20)
#define RDNA4X_V4_FEAT_SHADER_RESOURCE_MIN_LOD       (UINT64_C(1) << 21)
#define RDNA4X_V4_FEAT_FRAGMENT_STORES_ATOMICS       (UINT64_C(1) << 22)
#define RDNA4X_V4_FEAT_VERTEX_STORES_ATOMICS         (UINT64_C(1) << 23)
#define RDNA4X_V4_FEAT_DESCRIPTOR_INDEXING           (UINT64_C(1) << 24)
#define RDNA4X_V4_FEAT_MAINTENANCE4                  (UINT64_C(1) << 25)
#define RDNA4X_V4_FEAT_SYNCHRONIZATION2              (UINT64_C(1) << 26)
#define RDNA4X_V4_FEAT_VULKAN_MEMORY_MODEL           (UINT64_C(1) << 27)
#define RDNA4X_V4_FEAT_STORAGE_16BIT                 (UINT64_C(1) << 28)
#define RDNA4X_V4_FEAT_STORAGE_8BIT                  (UINT64_C(1) << 29)
#define RDNA4X_V4_FEAT_INT64_ATOMICS                 (UINT64_C(1) << 30)
#define RDNA4X_V4_FEAT_COOPERATIVE_MATRIX            (UINT64_C(1) << 31)
#define RDNA4X_V4_FEAT_SHADER_BFLOAT16               (UINT64_C(1) << 32)
#define RDNA4X_V4_FEAT_SHADER_FLOAT8                 (UINT64_C(1) << 33)
#define RDNA4X_V4_FEAT_FRAGMENT_SHADER_BARYCENTRIC   (UINT64_C(1) << 34)
#define RDNA4X_V4_FEAT_SHADER_RESOURCE_RESIDENCY     (UINT64_C(1) << 35)
#define RDNA4X_V4_FEAT_FRAGMENT_SHADER_PIXEL_INTERLOCK (UINT64_C(1) << 36)
#define RDNA4X_V4_FEAT_SHADER_SPLIT_BARRIER          (UINT64_C(1) << 37)
#define RDNA4X_V4_FEAT_GARNET_SWMMAC                 (UINT64_C(1) << 38)
#define RDNA4X_V4_FEAT_INT_DOT_PRODUCT               (UINT64_C(1) << 39)
/* Bit 40 uses inverted opt-out polarity (0 = StorageImageMultisample enabled, default on RDNA4). */
#define RDNA4X_V4_FEAT_NO_STORAGE_IMAGE_MULTISAMPLE  (UINT64_C(1) << 40)
#define RDNA4X_V4_FEAT_DYNAMIC_RENDERING_LOCAL_READ  (UINT64_C(1) << 41)
#define RDNA4X_V4_FEAT_ATOMIC_FLOAT32                (UINT64_C(1) << 42)
#define RDNA4X_V4_FEAT_ATOMIC_FLOAT32_MINMAX         (UINT64_C(1) << 43)
#define RDNA4X_V4_FEAT_COMPUTE_DERIVATIVES           (UINT64_C(1) << 44)
#define RDNA4X_V4_FEAT_MAINTENANCE8                  (UINT64_C(1) << 45)
#define RDNA4X_V4_FEAT_MAXIMAL_RECONVERGENCE         (UINT64_C(1) << 46)
#define RDNA4X_V4_FEAT_SUBGROUP_UNIFORM_CF           (UINT64_C(1) << 47)
#define RDNA4X_V4_FEAT_SHADER_FMA                    (UINT64_C(1) << 48)
#define RDNA4X_V4_FEAT_SUBGROUP_ROTATE               (UINT64_C(1) << 49)
#define RDNA4X_V4_FEAT_WORKGROUP_EXPLICIT_LAYOUT     (UINT64_C(1) << 50)
#define RDNA4X_V4_FEAT_SHADER_QUAD_CONTROL           (UINT64_C(1) << 51)
#define RDNA4X_V4_FEAT_ROAA_COLOR                    (UINT64_C(1) << 52)
#define RDNA4X_V4_FEAT_ATTACHMENT_FEEDBACK_LOOP      (UINT64_C(1) << 53)
#define RDNA4X_V4_FEAT_SHADER_STENCIL_EXPORT         (UINT64_C(1) << 54)
#define RDNA4X_V4_FEAT_PROVOKING_VERTEX_LAST         (UINT64_C(1) << 55)
#define RDNA4X_V4_FEAT_BORDER_COLOR_SWIZZLE          (UINT64_C(1) << 56)
#define RDNA4X_V4_FEAT_DEPTH_CLAMP_CLIP              (UINT64_C(1) << 57)
#define RDNA4X_V4_FEAT_SHADER_FLOAT64                (UINT64_C(1) << 58)
#define RDNA4X_V4_FEAT_STORAGE_IO16_PC               (UINT64_C(1) << 59)
#define RDNA4X_V4_FEAT_ATOMIC_FLOAT16                (UINT64_C(1) << 60)
#define RDNA4X_V4_FEAT_IMAGE_INT64_ATOMICS           (UINT64_C(1) << 61)

/* Compile option flags. */
#define RDNA4X_V4_OPT_OPENCL_MODE        (1u << 0)
#define RDNA4X_V4_OPT_STANDALONE_STAGE   (1u << 1)
#define RDNA4X_V4_OPT_WIDE_BUFFERS       (1u << 2)
#define RDNA4X_V4_OPT_RT_CURVES          (1u << 3)
#define RDNA4X_V4_OPT_RT_MOTION          (1u << 4)
#define RDNA4X_V4_OPT_RT_IFT             (1u << 5)
#define RDNA4X_V4_OPT_NO_FOLD_MATMUL2D        (1u << 6)
#define RDNA4X_V4_OPT_NATIVE_FASTPATH         (1u << 7)
#define RDNA4X_V4_OPT_RASTERIZATION_DISABLED  (1u << 8)
#define RDNA4X_V4_OPT_PARTIAL_THREADGROUPS    (1u << 9)

static inline uint32_t rdna4x_v4_apply_fastpath_env(uint32_t opts, const char *envVal) {
    if (envVal && strcmp(envVal, "0") == 0) {
        return opts & ~RDNA4X_V4_OPT_NATIVE_FASTPATH;
    }
    if (envVal && strcmp(envVal, "1") == 0) {
        return opts | RDNA4X_V4_OPT_NATIVE_FASTPATH;
    }
    return opts;
}

static inline uint32_t rdna4x_v4_apply_rasterization_opt(uint32_t opts, int rasterization_enabled) {
    if (!rasterization_enabled) {
        return opts | RDNA4X_V4_OPT_RASTERIZATION_DISABLED;
    }
    return opts & ~RDNA4X_V4_OPT_RASTERIZATION_DISABLED;
}

#define RDNA4X_V4_RT_PROFILE_TRIANGLE_SINGLE    (1u << 0)
#define RDNA4X_V4_RT_PROFILE_TRIANGLE_MULTI     (1u << 1)
#define RDNA4X_V4_RT_PROFILE_PROCEDURAL_ANY_HIT (1u << 2)

#define RDNA4X_V4_RT_RAYGEN_ALLOW_PROCEDURAL    (1u << 0)
#define RDNA4X_V4_RT_RAYGEN_PER_GEOM_SBT        (1u << 1)
#define RDNA4X_V4_RT_RAYGEN_ALLOW_ANY_HIT       (1u << 2)

#define RDNA4X_V4_RT_STAGE_INTERSECTION         0u
#define RDNA4X_V4_RT_STAGE_ANY_HIT              1u
#define RDNA4X_V4_RT_STAGE_CALLABLE             2u

#define RDNA4X_V4_MAX_VERTEX_LAYOUTS            31u
#define RDNA4X_V4_MAX_VERTEX_ATTRIBUTES         31u
#define RDNA4X_V4_STRIDE_DYNAMIC                0xFFFFFFFFu

/* MTLStepFunction raw values (0..4 match MTLVertexStepFunction; 5..8 are compute stage-in). */
#define RDNA4X_V4_STEP_CONSTANT                 0u
#define RDNA4X_V4_STEP_PER_VERTEX               1u
#define RDNA4X_V4_STEP_PER_INSTANCE             2u
#define RDNA4X_V4_STEP_PER_PATCH                3u
#define RDNA4X_V4_STEP_PER_PATCH_CONTROL_POINT  4u
#define RDNA4X_V4_STEP_THREAD_POS_IN_GRID_X     5u
#define RDNA4X_V4_STEP_THREAD_POS_IN_GRID_Y     6u
#define RDNA4X_V4_STEP_THREAD_POS_IN_GRID_X_IDX 7u
#define RDNA4X_V4_STEP_THREAD_POS_IN_GRID_Y_IDX 8u

/* Compute stageInputDescriptor index metadata packed into rdna4x_v4_vertex_descriptor_t.reserved
 * (render vertex descriptors keep reserved == 0; non-indexed compute layouts also keep 0):
 *   bits [0..4] = indexBufferIndex (0..30)
 *   bit  [8]    = indexType (0 = MTLIndexTypeUInt16, 1 = MTLIndexTypeUInt32). */
#define RDNA4X_V4_STAGE_IN_INDEX_BUF_MASK       0x1Fu
#define RDNA4X_V4_STAGE_IN_INDEX_TYPE_SHIFT     8u
#define RDNA4X_V4_STAGE_IN_INDEX_TYPE_MASK      0x1u
#define RDNA4X_V4_STAGE_IN_RESERVED_VALID_MASK  0x11Fu

/* Wire-ABI C structs verified by tools/rdna4/check-dep-abi.py. */
typedef struct {
    uint32_t buffer_index;
    uint32_t stride;
    uint32_t step_function;
    uint32_t step_rate;
} rdna4x_v4_vertex_buffer_layout_t;

typedef struct {
    uint32_t attribute_index;
    uint32_t format;
    uint32_t offset;
    uint32_t buffer_index;
} rdna4x_v4_vertex_attribute_t;

typedef struct {
    uint32_t struct_size;
    uint32_t layout_count;
    uint32_t attribute_count;
    uint32_t reserved;
    const rdna4x_v4_vertex_buffer_layout_t *layouts;
    const rdna4x_v4_vertex_attribute_t *attributes;
} rdna4x_v4_vertex_descriptor_t;

typedef struct {
    const uint8_t *symbol;
    size_t symbol_len;
    const uint8_t *air;
    size_t air_len;
} rdna4x_v4_linked_t;

typedef struct gm2vrt_air_module rdna4x_v4_module_t;

typedef struct {
    const uint8_t *symbol;
    size_t symbol_len;
    const rdna4x_v4_module_t *module;
} rdna4x_v4_linked_handle_t;

typedef struct {
    uint32_t struct_size;
    uint32_t version;
    uint32_t api_version;
    uint32_t max_push_constants_size;
    uint32_t subgroup_size;
    uint32_t min_subgroup_size;
    uint32_t max_subgroup_size;
    uint32_t max_compute_shared_memory_size;
    uint32_t max_compute_workgroup_invocations;
    uint32_t max_compute_workgroup_size_x;
    uint32_t max_compute_workgroup_size_y;
    uint32_t max_compute_workgroup_size_z;
    uint32_t min_storage_buffer_offset_alignment;
    uint32_t max_storage_buffer_range;
    uint64_t feature_flags;
    uint64_t reserved;
} rdna4x_v4_device_profile_t;

typedef struct {
    uint32_t struct_size;
    uint32_t version;
    uint32_t flags;
    uint32_t raster_samples;
    uint32_t timeout_ms;
    uint32_t color_format_count;
    uint32_t color_formats[8];
    uint32_t depth_format;
    uint32_t stencil_format;
    const rdna4x_v4_vertex_descriptor_t *vertex_descriptor;
} rdna4x_v4_compile_options_t;

/* Specialization constant kinds 0..9. */
typedef enum {
    RDNA4X_V4_SPEC_LOCAL_SIZE_X      = 0u,
    RDNA4X_V4_SPEC_LOCAL_SIZE_Y      = 1u,
    RDNA4X_V4_SPEC_LOCAL_SIZE_Z      = 2u,
    RDNA4X_V4_SPEC_FLAT_LOCAL_SIZE   = 3u,
    RDNA4X_V4_SPEC_DEEP_THREADGROUP  = 4u,
    RDNA4X_V4_SPEC_WORKGROUP_SIZE_X  = 5u,
    RDNA4X_V4_SPEC_WORKGROUP_SIZE_Y  = 6u,
    RDNA4X_V4_SPEC_WORKGROUP_SIZE_Z  = 7u,
    RDNA4X_V4_SPEC_MULTI_REGION      = 8u,
    RDNA4X_V4_SPEC_TG_LENGTH         = 9u,
} rdna4x_v4_spec_key_kind_t;

typedef struct {
    uint32_t id;
    uint32_t kind;
    uint32_t index;
} rdna4x_v4_spec_entry_t;

typedef struct {
    uint32_t        local_xyz[3];
    uint32_t        flags;
    int             multi_region;
    const uint32_t *tg_lengths;
    size_t          tg_count;
} rdna4x_v4_dispatch_spec_t;

/* Dynamic shader/AIR/descriptor/RT symbol table for libgarnet_m2vrt.dylib (GM2VRT_ABI_VERSION == 2). */
typedef struct {
    void *dl;
    uint32_t (*abi_version)(void);
    void (*freep)(uint8_t *ptr, size_t len);
    int (*profile_fingerprint)(const rdna4x_v4_device_profile_t *profile, uint8_t *out_sha256, char *err, size_t err_len);
    int (*inspect_air)(const uint8_t *air, size_t air_len, uint8_t **out_json, size_t *out_json_len, char *err, size_t err_len);
    int (*translate_stage)(const uint8_t *air, size_t air_len, const uint8_t *entry_name, size_t entry_name_len, const rdna4x_v4_linked_t *linked, size_t nlinked, const rdna4x_v4_device_profile_t *profile, const rdna4x_v4_compile_options_t *opts, uint8_t **out_spv, size_t *out_spv_len, uint8_t **out_meta, size_t *out_meta_len, char *err, size_t err_len);
    int (*translate_matmul2d)(const uint8_t *air, size_t air_len, const uint8_t *entry_name, size_t entry_name_len, const rdna4x_v4_device_profile_t *profile, uint8_t **out_spv, size_t *out_spv_len, uint8_t **out_meta, size_t *out_meta_len, char *err, size_t err_len);
    int (*translate_render)(const uint8_t *vert_air, size_t vert_air_len, const uint8_t *vert_name, size_t vert_name_len, const uint8_t *frag_air, size_t frag_air_len, const uint8_t *frag_name, size_t frag_name_len, const rdna4x_v4_device_profile_t *profile, const rdna4x_v4_compile_options_t *opts, uint8_t **out_vert_spv, size_t *out_vert_spv_len, uint8_t **out_frag_spv, size_t *out_frag_spv_len, uint8_t **out_meta, size_t *out_meta_len, char *err, size_t err_len);
    int (*translate_render_linked)(const uint8_t *vert_air, size_t vert_air_len, const uint8_t *vert_name, size_t vert_name_len, const rdna4x_v4_linked_t *vert_linked, size_t nvert_linked, const uint8_t *frag_air, size_t frag_air_len, const uint8_t *frag_name, size_t frag_name_len, const rdna4x_v4_linked_t *frag_linked, size_t nfrag_linked, const rdna4x_v4_device_profile_t *profile, const rdna4x_v4_compile_options_t *opts, uint8_t **out_vert_spv, size_t *out_vert_spv_len, uint8_t **out_frag_spv, size_t *out_frag_spv_len, uint8_t **out_meta, size_t *out_meta_len, char *err, size_t err_len);
    int (*specialize_spirv)(const uint8_t *spv, size_t spv_len, const uint32_t *spec_ids, const uint32_t *spec_vals, size_t count, uint8_t **out_spv, size_t *out_spv_len, char *err, size_t err_len);
    int (*texture_word)(uint32_t pixel_format, uint32_t swz_r, uint32_t swz_g, uint32_t swz_b, uint32_t swz_a, uint32_t *out_word);
    uint32_t (*bicubic_texels)(uint32_t mtl_pixel_format, uint32_t swizzle_packed);
    uint32_t (*int_channels)(uint32_t mtl_pixel_format);
    int (*sampler_word)(uint32_t min_filter, uint32_t mag_filter, uint32_t mip_filter, uint32_t s_addr, uint32_t t_addr, uint32_t r_addr, uint32_t border_color, uint32_t normalized_coords, float lod_min_clamp, float lod_max_clamp, uint32_t max_anisotropy, uint32_t compare_func, uint32_t reduction_mode, uint32_t *out_word);
    uint32_t (*rt_pipeline_profile)(const uint8_t *air, size_t air_len);
    int (*lower_rt_raygen)(const uint8_t *spv, size_t spv_len, uint32_t flags, uint8_t **out_spv, size_t *out_spv_len, char *err, size_t err_len);
    int (*lower_rt_stage)(const uint8_t *air, size_t air_len, const uint8_t *symbol, size_t symbol_len, uint32_t stage_kind, const rdna4x_v4_device_profile_t *profile, uint8_t **out_spv, size_t *out_spv_len, char *err, size_t err_len);
    int (*module_create)(const uint8_t *air, size_t air_len, rdna4x_v4_module_t **out_module, char *err, size_t err_len);
    void (*module_destroy)(rdna4x_v4_module_t *module);
    int (*translate_stage_modules)(const rdna4x_v4_module_t *module, const uint8_t *entry_name, size_t entry_name_len, const rdna4x_v4_linked_handle_t *linked, size_t nlinked, const rdna4x_v4_device_profile_t *profile, const rdna4x_v4_compile_options_t *opts, uint8_t **out_spv, size_t *out_spv_len, uint8_t **out_meta, size_t *out_meta_len, char *err, size_t err_len);
    int (*translate_render_modules)(const rdna4x_v4_module_t *vert_module, const uint8_t *vert_name, size_t vert_name_len, const rdna4x_v4_linked_handle_t *vert_linked, size_t nvert_linked, const rdna4x_v4_module_t *frag_module, const uint8_t *frag_name, size_t frag_name_len, const rdna4x_v4_linked_handle_t *frag_linked, size_t nfrag_linked, const rdna4x_v4_device_profile_t *profile, const rdna4x_v4_compile_options_t *opts, uint8_t **out_vert_spv, size_t *out_vert_spv_len, uint8_t **out_frag_spv, size_t *out_frag_spv_len, uint8_t **out_meta, size_t *out_meta_len, char *err, size_t err_len);
} rdna4x_v4_xlib;

static inline int rdna4x_v4_xlib_load(rdna4x_v4_xlib *x, const char *path, char *err, size_t err_len) {
    if (!x || !path || !path[0]) return -1;
    memset(x, 0, sizeof(*x));
    void *h = dlopen(path, RTLD_LOCAL | RTLD_NOW);
    if (!h) {
        if (err && err_len) snprintf(err, err_len, "dlopen failed: %s", dlerror());
        return -1;
    }
    x->dl = h;
    *(void **)&x->abi_version = dlsym(h, "gm2vrt_abi_version");
    *(void **)&x->freep = dlsym(h, "gm2vrt_bytes_free");
    *(void **)&x->profile_fingerprint = dlsym(h, "gm2vrt_shader_profile_fingerprint");
    *(void **)&x->inspect_air = dlsym(h, "gm2vrt_shader_inspect_air");
    *(void **)&x->translate_stage = dlsym(h, "gm2vrt_shader_translate_stage");
    *(void **)&x->translate_matmul2d = dlsym(h, "gm2vrt_shader_translate_matmul2d");
    *(void **)&x->translate_render = dlsym(h, "gm2vrt_shader_translate_render");
    *(void **)&x->translate_render_linked = dlsym(h, "gm2vrt_shader_translate_render_linked");
    *(void **)&x->specialize_spirv = dlsym(h, "gm2vrt_shader_specialize_spirv");
    *(void **)&x->texture_word = dlsym(h, "gm2vrt_desc_texture_word");
    *(void **)&x->bicubic_texels = dlsym(h, "gm2vrt_desc_bicubic_texels");
    *(void **)&x->int_channels = dlsym(h, "gm2vrt_desc_int_channels");
    *(void **)&x->sampler_word = dlsym(h, "gm2vrt_desc_sampler_word");
    *(void **)&x->rt_pipeline_profile = dlsym(h, "gm2vrt_rt_pipeline_profile");
    *(void **)&x->lower_rt_raygen = dlsym(h, "gm2vrt_rt_lower_raygen");
    *(void **)&x->lower_rt_stage = dlsym(h, "gm2vrt_rt_lower_stage");
    *(void **)&x->module_create = dlsym(h, "gm2vrt_air_module_create");
    *(void **)&x->module_destroy = dlsym(h, "gm2vrt_air_module_destroy");
    *(void **)&x->translate_stage_modules = dlsym(h, "gm2vrt_shader_translate_stage_modules");
    *(void **)&x->translate_render_modules = dlsym(h, "gm2vrt_shader_translate_render_modules");

    if (!x->abi_version || !x->freep || !x->profile_fingerprint || !x->inspect_air ||
        !x->translate_stage || !x->translate_render || !x->specialize_spirv ||
        !x->texture_word || !x->sampler_word) {
        if (err && err_len) snprintf(err, err_len, "missing required gm2vrt ABI v2 symbol");
        return -1;
    }
    if (x->abi_version() != GM2VRT_ABI_VERSION) {
        if (err && err_len) {
            snprintf(err, err_len, "gm2vrt ABI version mismatch: expected %u got %u",
                     GM2VRT_ABI_VERSION, x->abi_version());
        }
        return -1;
    }
    return 0;
}

/* Inline pure-C helpers used by descriptor binding and native tests. */
static inline uint64_t rdna4x_v4_encode_resource_id(uint32_t slot, uint32_t word) {
    if (slot == 0u) return 0ull;
    return (((uint64_t)word) << 32u) | (uint64_t)slot;
}

static inline int rdna4x_v4_slot_guest_base(uint64_t gpu_va, uint64_t *out_base) {
    if (gpu_va == 0ull || !out_base) return 0;
    *out_base = gpu_va - RDNA4X_V4_SLOT_GUEST_BIAS;
    return 1;
}

static inline int rdna4x_v4_private_arena_bytes(uint32_t slot_bytes, uint64_t max_threads, uint64_t *out_bytes) {
    if (!out_bytes) return 0;
    if (slot_bytes == 0u) { *out_bytes = 0ull; return 1; }
    if (max_threads == 0ull || (uint64_t)slot_bytes > UINT64_MAX / max_threads) return 0;
    uint64_t raw = (uint64_t)slot_bytes * max_threads;
    if (raw > UINT64_MAX - 15ull) return 0;
    *out_bytes = (raw + 15ull) & ~15ull;
    return 1;
}

static inline int rdna4x_v4_build_spec_values(const rdna4x_v4_spec_entry_t *entries, size_t nentries,
                                              const rdna4x_v4_dispatch_spec_t *ds,
                                              uint32_t *ids_out, uint32_t *vals_out,
                                              size_t cap, size_t *count_out) {
    if (!entries || !ds || !ids_out || !vals_out || !count_out || nentries > cap) return -1;
    uint32_t lx = ds->local_xyz[0] ? ds->local_xyz[0] : 1u;
    uint32_t ly = ds->local_xyz[1] ? ds->local_xyz[1] : 1u;
    uint32_t lz = ds->local_xyz[2] ? ds->local_xyz[2] : 1u;
    uint64_t flat = (uint64_t)lx * (uint64_t)ly * (uint64_t)lz;
    if (flat == 0ull || flat > UINT32_MAX) return -1;
    uint32_t deep = (lz > RDNA4X_V4_DEEP_TG_THRESHOLD) ? 1u : 0u;
    for (size_t i = 0u; i < nentries; ++i) {
        ids_out[i] = entries[i].id;
        switch (entries[i].kind) {
        case RDNA4X_V4_SPEC_LOCAL_SIZE_X:     vals_out[i] = lx; break;
        case RDNA4X_V4_SPEC_LOCAL_SIZE_Y:     vals_out[i] = ly; break;
        case RDNA4X_V4_SPEC_LOCAL_SIZE_Z:     vals_out[i] = lz; break;
        case RDNA4X_V4_SPEC_FLAT_LOCAL_SIZE:  vals_out[i] = (uint32_t)flat; break;
        case RDNA4X_V4_SPEC_DEEP_THREADGROUP: vals_out[i] = deep; break;
        case RDNA4X_V4_SPEC_WORKGROUP_SIZE_X: vals_out[i] = deep ? (uint32_t)flat : lx; break;
        case RDNA4X_V4_SPEC_WORKGROUP_SIZE_Y: vals_out[i] = deep ? 1u : ly; break;
        case RDNA4X_V4_SPEC_WORKGROUP_SIZE_Z: vals_out[i] = deep ? 1u : lz; break;
        case RDNA4X_V4_SPEC_MULTI_REGION:     vals_out[i] = ds->multi_region ? 1u : 0u; break;
        case RDNA4X_V4_SPEC_TG_LENGTH:
            if (!ds->tg_lengths || entries[i].index >= ds->tg_count) return -1;
            vals_out[i] = ds->tg_lengths[entries[i].index];
            break;
        default:
            return -1;
        }
    }
    *count_out = nentries;
    return 0;
}

static inline void rdna4x_v4_cache_key(char out[17], const uint8_t uuid[16],
                                       const uint8_t fp[32], const char *build_id) {
    gm_sha256_ctx_t ctx;
    gm_sha256_init(&ctx);
    gm_sha256_update(&ctx, RDNA4X_V4_KEY_TAG, strlen(RDNA4X_V4_KEY_TAG));
    if (uuid) gm_sha256_update(&ctx, uuid, 16u);
    if (fp) gm_sha256_update(&ctx, fp, 32u);
    if (build_id) gm_sha256_update(&ctx, build_id, strlen(build_id));
    uint32_t wv = RDNA4X_V4_WMMA_VERSION;
    gm_sha256_update(&ctx, &wv, sizeof(wv));
    uint8_t digest[32];
    gm_sha256_final(&ctx, digest);
    gm_hex_encode(digest, 8u, out);
}

static inline int rdna4x_v4_render_cache_sha_v2(char out[65], const char *vsha, const char *fsha,
                                                const uint32_t *color_fmts, uint32_t ncolors,
                                                uint32_t depth_fmt, uint32_t stencil_fmt,
                                                uint32_t samples,
                                                const rdna4x_v4_vertex_descriptor_t *vd) {
    if (!out || !vsha) return -1;
    gm_sha256_ctx_t ctx;
    gm_sha256_init(&ctx);
    gm_sha256_update(&ctx, "rpair-v4", 8u);
    gm_sha256_update(&ctx, vsha, strlen(vsha));
    if (fsha) gm_sha256_update(&ctx, fsha, strlen(fsha));
    gm_sha256_update(&ctx, &ncolors, sizeof(ncolors));
    if (ncolors && color_fmts) gm_sha256_update(&ctx, color_fmts, ncolors * sizeof(uint32_t));
    gm_sha256_update(&ctx, &depth_fmt, sizeof(depth_fmt));
    gm_sha256_update(&ctx, &stencil_fmt, sizeof(stencil_fmt));
    gm_sha256_update(&ctx, &samples, sizeof(samples));
    if (vd && (vd->layout_count > 0u || vd->attribute_count > 0u)) {
        gm_sha256_update(&ctx, &vd->layout_count, sizeof(vd->layout_count));
        if (vd->layout_count && vd->layouts)
            gm_sha256_update(&ctx, vd->layouts, vd->layout_count * sizeof(*vd->layouts));
        gm_sha256_update(&ctx, &vd->attribute_count, sizeof(vd->attribute_count));
        if (vd->attribute_count && vd->attributes)
            gm_sha256_update(&ctx, vd->attributes, vd->attribute_count * sizeof(*vd->attributes));
    }
    uint8_t digest[32];
    gm_sha256_final(&ctx, digest);
    gm_hex_encode(digest, 32u, out);
    return 0;
}

static inline int rdna4x_v4_render_cache_sha(char out[65], const char *vsha, const char *fsha,
                                             const uint32_t *color_fmts, uint32_t ncolors,
                                             uint32_t depth_fmt, uint32_t stencil_fmt,
                                             uint32_t samples) {
    return rdna4x_v4_render_cache_sha_v2(out, vsha, fsha, color_fmts, ncolors,
                                         depth_fmt, stencil_fmt, samples, NULL);
}

static inline int rdna4x_v4_stage_input_is_indexed_step(uint32_t step_function) {
    return (step_function == RDNA4X_V4_STEP_THREAD_POS_IN_GRID_X_IDX ||
            step_function == RDNA4X_V4_STEP_THREAD_POS_IN_GRID_Y_IDX) ? 1 : 0;
}

static inline int rdna4x_v4_stage_input_pack_index(uint32_t index_type,
                                                   uint32_t index_buffer_index,
                                                   int has_indexed_layout,
                                                   uint32_t *out_reserved) {
    if (!out_reserved) return -1;
    if (!has_indexed_layout) {
        *out_reserved = 0u;
        return 0;
    }
    if (index_type > 1u || index_buffer_index >= RDNA4X_V4_MAX_VERTEX_LAYOUTS) return -1;
    *out_reserved = (index_type << RDNA4X_V4_STAGE_IN_INDEX_TYPE_SHIFT) |
                    (index_buffer_index & RDNA4X_V4_STAGE_IN_INDEX_BUF_MASK);
    return 0;
}

static inline int rdna4x_v4_stage_input_unpack_index(uint32_t reserved,
                                                     uint32_t *out_index_type,
                                                     uint32_t *out_index_buffer_index) {
    if ((reserved & ~RDNA4X_V4_STAGE_IN_RESERVED_VALID_MASK) != 0u) return -1;
    const uint32_t buf_idx = reserved & RDNA4X_V4_STAGE_IN_INDEX_BUF_MASK;
    if (buf_idx >= RDNA4X_V4_MAX_VERTEX_LAYOUTS) return -1;
    const uint32_t itype = (reserved >> RDNA4X_V4_STAGE_IN_INDEX_TYPE_SHIFT) & RDNA4X_V4_STAGE_IN_INDEX_TYPE_MASK;
    if (out_index_type) *out_index_type = itype;
    if (out_index_buffer_index) *out_index_buffer_index = buf_idx;
    return 0;
}

static inline int rdna4x_v4_vertex_descriptor_validate(const rdna4x_v4_vertex_descriptor_t *vd,
                                                       int is_compute) {
    if (!vd) return 0;
    if (vd->struct_size != (uint32_t)sizeof(*vd)) return -1;
    if (vd->layout_count > RDNA4X_V4_MAX_VERTEX_LAYOUTS ||
        vd->attribute_count > RDNA4X_V4_MAX_VERTEX_ATTRIBUTES) {
        return -1;
    }
    if ((vd->layout_count > 0u && !vd->layouts) ||
        (vd->attribute_count > 0u && !vd->attributes)) {
        return -1;
    }
    if (!is_compute) {
        if (vd->reserved != 0u) return -1;
    } else if (rdna4x_v4_stage_input_unpack_index(vd->reserved, NULL, NULL) != 0) {
        return -1;
    }
    for (uint32_t i = 0u; i < vd->layout_count; ++i) {
        if (vd->layouts[i].buffer_index >= RDNA4X_V4_MAX_VERTEX_LAYOUTS) return -1;
    }
    for (uint32_t i = 0u; i < vd->attribute_count; ++i) {
        if (vd->attributes[i].attribute_index >= RDNA4X_V4_MAX_VERTEX_ATTRIBUTES ||
            vd->attributes[i].buffer_index >= RDNA4X_V4_MAX_VERTEX_LAYOUTS) {
            return -1;
        }
    }
    return 0;
}

/* Return 1 if vertex buffer layouts should be forwarded to metal2vulkan, or 0
 * when both the descriptor has zero valid attributes and the vertex function
 * declares no [[stage_in]] inputs (vertex-pulling shaders such as Blender
 * gpu_shader_3D_polyline_smooth_color). Preserves strict check_layouts() for
 * all shaders that use stage-in or declare any vertex attribute. */
static inline int rdna4x_v4_should_forward_vertex_layouts(uint32_t attribute_count,
                                                          int vs_has_stage_in) {
    return (attribute_count > 0u || vs_has_stage_in != 0) ? 1 : 0;
}

static inline int rdna4x_v4_init_stage_compile_options(rdna4x_v4_compile_options_t *opts,
                                                       uint32_t flags,
                                                       const rdna4x_v4_vertex_descriptor_t *stage_input) {
    if (!opts) return -1;
    if (stage_input && rdna4x_v4_vertex_descriptor_validate(stage_input, 1) != 0) return -1;
    const int has_vd = (stage_input && (stage_input->layout_count > 0u || stage_input->attribute_count > 0u)) ? 1 : 0;
    memset(opts, 0, sizeof(*opts));
    opts->struct_size = (uint32_t)sizeof(*opts);
    opts->version = RDNA4X_V4_ABI_VERSION;
    opts->flags = flags;
    if (has_vd) opts->vertex_descriptor = stage_input;
    return 0;
}

static inline int rdna4x_v4_stage_cache_sha_with_vdesc(char out[65],
                                                       const char *base_sha,
                                                       const rdna4x_v4_vertex_descriptor_t *vd) {
    if (out) out[0] = '\0';
    if (!out || !base_sha || strlen(base_sha) != 64u) return -1;
    if (vd && rdna4x_v4_vertex_descriptor_validate(vd, 1) != 0) return -1;
    if (!vd || (vd->layout_count == 0u && vd->attribute_count == 0u)) {
        memcpy(out, base_sha, 65u);
        return 0;
    }
    gm_sha256_ctx_t ctx;
    gm_sha256_init(&ctx);
    gm_sha256_update(&ctx, "stage-vd-v1", 11u);
    gm_sha256_update(&ctx, base_sha, 64u);
    gm_sha256_update(&ctx, &vd->reserved, sizeof(vd->reserved));
    gm_sha256_update(&ctx, &vd->layout_count, sizeof(vd->layout_count));
    for (uint32_t i = 0u; i < vd->layout_count; ++i) {
        const uint32_t lfields[4] = {
            vd->layouts[i].buffer_index,
            vd->layouts[i].stride,
            vd->layouts[i].step_function,
            vd->layouts[i].step_rate,
        };
        gm_sha256_update(&ctx, lfields, sizeof(lfields));
    }
    gm_sha256_update(&ctx, &vd->attribute_count, sizeof(vd->attribute_count));
    for (uint32_t i = 0u; i < vd->attribute_count; ++i) {
        const uint32_t afields[4] = {
            vd->attributes[i].attribute_index,
            vd->attributes[i].format,
            vd->attributes[i].offset,
            vd->attributes[i].buffer_index,
        };
        gm_sha256_update(&ctx, afields, sizeof(afields));
    }
    uint8_t digest[32];
    gm_sha256_final(&ctx, digest);
    gm_hex_encode(digest, 32u, out);
    return 0;
}

static inline int rdna4x_v4_meta_needs_json_dict(const char *meta, size_t len) {
    return gm_xlate_meta_needs_full_json(meta, len) ? 1 : 0;
}

static inline int rdna4x_v4_write_atomic(const char *path, const void *data, size_t len) {
    return gm_xlate_write_atomic(path, data, len);
}

static inline int rdna4x_v4_select_disk_cache(const char *user_dir, const char *tmp_dir,
                                              const char *key, char *out_dir, size_t cap) {
    return gm_xlate_select_disk_cache(user_dir, tmp_dir, RDNA4X_V4_CACHE_SUB, key, out_dir, cap);
}

static inline int rdna4x_v4_store_cache_entry(const char *dir, gm_xlate_memcache_t *mc,
                                              const char *sha,
                                              const uint8_t *spv, size_t spv_len,
                                              const uint8_t *meta, size_t meta_len,
                                              const char *tag, char *err, size_t err_cap) {
    (void)tag;
    int rc = gm_xlate_store_cache_entry(dir, mc, sha, spv, spv_len, meta, meta_len,
                                        NULL, NULL, NULL);
    if (rc != 0 && err && err_cap) snprintf(err, err_cap, "cache store failed");
    return rc == 0 ? 0 : -1;
}

static inline int rdna4x_v4_copy_translated_output(const uint8_t *spv, size_t spv_len,
                                                   const uint8_t *meta, size_t meta_len,
                                                   uint8_t **out_spv, size_t *out_spv_len,
                                                   uint8_t **out_meta, size_t *out_meta_len,
                                                   char *err, size_t err_cap) {
    if (out_spv) *out_spv = NULL;
    if (out_spv_len) *out_spv_len = 0u;
    if (out_meta) *out_meta = NULL;
    if (out_meta_len) *out_meta_len = 0u;
    if (!spv || spv_len < 20u || (spv_len & 3u) != 0u || spv_len > GM_XLATE_MAX_SPV) {
        if (err && err_cap) snprintf(err, err_cap, "translator returned invalid SPIR-V size");
        return -1;
    }
    uint32_t magic = 0u;
    memcpy(&magic, spv, sizeof(magic));
    if (magic != GM_SPV_MAGIC) {
        if (err && err_cap) snprintf(err, err_cap, "translator returned invalid SPIR-V magic");
        return -1;
    }
    if (meta_len > GM_XLATE_MAX_META) {
        if (err && err_cap) snprintf(err, err_cap, "translator returned oversized metadata");
        return -1;
    }
    if (out_spv) {
        uint8_t *sc = (uint8_t *)malloc(spv_len);
        if (!sc) {
            if (err && err_cap) snprintf(err, err_cap, "out of memory copying translated SPIR-V");
            return -1;
        }
        memcpy(sc, spv, spv_len);
        uint8_t *mc_b = NULL;
        if (out_meta && meta && meta_len > 0u) {
            mc_b = (uint8_t *)malloc(meta_len);
            if (!mc_b) {
                free(sc);
                if (err && err_cap) snprintf(err, err_cap, "out of memory copying translated metadata");
                return -1;
            }
            memcpy(mc_b, meta, meta_len);
        }
        *out_spv = sc;
        if (out_spv_len) *out_spv_len = spv_len;
        if (out_meta) *out_meta = mc_b;
        if (out_meta_len) *out_meta_len = mc_b ? meta_len : 0u;
    }
    return 0;
}

static inline int rdna4x_v4_translate_stage_to_cache_out(
    const rdna4x_v4_xlib *xl, const char *dir, gm_xlate_memcache_t *mc,
    const char *sha, const uint8_t *air, size_t air_len, const char *entry,
    const rdna4x_v4_linked_t *linked, size_t nlinked,
    const rdna4x_v4_device_profile_t *prof, const rdna4x_v4_compile_options_t *opts,
    uint8_t **out_spv, size_t *out_spv_len,
    uint8_t **out_meta, size_t *out_meta_len,
    char *err, size_t err_cap) {
    if (out_spv) *out_spv = NULL;
    if (out_spv_len) *out_spv_len = 0u;
    if (out_meta) *out_meta = NULL;
    if (out_meta_len) *out_meta_len = 0u;
    if (!xl || !xl->translate_stage || !xl->freep || !air || !air_len || !prof) return -1;
    uint8_t *spv = NULL, *meta = NULL;
    size_t spv_len = 0u, meta_len = 0u;
    int rc = xl->translate_stage(air, air_len, (const uint8_t *)entry, entry ? strlen(entry) : 0u,
                                 linked, nlinked, prof, opts,
                                 &spv, &spv_len, &meta, &meta_len, err, err_cap);
    if (rc != 0) return rc;
    int cr = rdna4x_v4_copy_translated_output(spv, spv_len, meta, meta_len,
                                              out_spv, out_spv_len, out_meta, out_meta_len,
                                              err, err_cap);
    int sr = 0;
    if (cr == 0) {
        sr = rdna4x_v4_store_cache_entry(dir, mc, sha, spv, spv_len, meta, meta_len, "v4",
                                         out_spv ? NULL : err, out_spv ? 0u : err_cap);
    }
    if (spv) xl->freep(spv, spv_len);
    if (meta) xl->freep(meta, meta_len);
    if (cr != 0) return cr;
    /* Direct-output callers already own valid translated bytes even if disk/memcache store failed. */
    return out_spv ? 0 : sr;
}

static inline int rdna4x_v4_translate_stage_to_cache(
    const rdna4x_v4_xlib *xl, const char *dir, gm_xlate_memcache_t *mc,
    const char *sha, const uint8_t *air, size_t air_len, const char *entry,
    const rdna4x_v4_linked_t *linked, size_t nlinked,
    const rdna4x_v4_device_profile_t *prof, const rdna4x_v4_compile_options_t *opts,
    char *err, size_t err_cap) {
    return rdna4x_v4_translate_stage_to_cache_out(
        xl, dir, mc, sha, air, air_len, entry, linked, nlinked, prof, opts,
        NULL, NULL, NULL, NULL, err, err_cap);
}

static inline int rdna4x_v4_translate_matmul2d_to_cache_out(
    const rdna4x_v4_xlib *xl, const char *dir, gm_xlate_memcache_t *mc,
    const char *sha, const uint8_t *air, size_t air_len, const char *entry,
    const rdna4x_v4_device_profile_t *prof,
    uint8_t **out_spv, size_t *out_spv_len,
    uint8_t **out_meta, size_t *out_meta_len,
    char *err, size_t err_cap) {
    if (out_spv) *out_spv = NULL;
    if (out_spv_len) *out_spv_len = 0u;
    if (out_meta) *out_meta = NULL;
    if (out_meta_len) *out_meta_len = 0u;
    if (!xl || !xl->translate_matmul2d || !xl->freep || !air || !air_len || !prof) return -1;
    if ((prof->feature_flags & RDNA4X_V4_FEAT_COOPERATIVE_MATRIX) == 0ull) return -1;
    uint8_t *spv = NULL, *meta = NULL;
    size_t spv_len = 0u, meta_len = 0u;
    int rc = xl->translate_matmul2d(air, air_len, (const uint8_t *)entry, entry ? strlen(entry) : 0u,
                                    prof, &spv, &spv_len, &meta, &meta_len, err, err_cap);
    if (rc != 0) return rc;
    int cr = rdna4x_v4_copy_translated_output(spv, spv_len, meta, meta_len,
                                              out_spv, out_spv_len, out_meta, out_meta_len,
                                              err, err_cap);
    int sr = 0;
    if (cr == 0) {
        sr = rdna4x_v4_store_cache_entry(dir, mc, sha, spv, spv_len, meta, meta_len, "mm2d",
                                         out_spv ? NULL : err, out_spv ? 0u : err_cap);
    }
    if (spv) xl->freep(spv, spv_len);
    if (meta) xl->freep(meta, meta_len);
    if (cr != 0) return cr;
    return out_spv ? 0 : sr;
}

static inline int rdna4x_v4_translate_matmul2d_to_cache(
    const rdna4x_v4_xlib *xl, const char *dir, gm_xlate_memcache_t *mc,
    const char *sha, const uint8_t *air, size_t air_len, const char *entry,
    const rdna4x_v4_device_profile_t *prof, char *err, size_t err_cap) {
    return rdna4x_v4_translate_matmul2d_to_cache_out(
        xl, dir, mc, sha, air, air_len, entry, prof,
        NULL, NULL, NULL, NULL, err, err_cap);
}




/* Limits for parsed bind_plan tables (bounded, deterministic, zero-OOM). */
#define RDNA4X_V4_MAX_SET0               64u
#define RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS 32u
#define RDNA4X_V4_MAX_STAGES              4u
#define RDNA4X_V4_MAX_SPEC               64u
/* Covers Metal max 128 textures + 31 buffers + 16 samplers + aux push fields per stage. */
#define RDNA4X_V4_MAX_PUSH_FIELDS       256u
#define RDNA4X_V4_MAX_VTX_BINDINGS       32u
#define RDNA4X_V4_MAX_VTX_ATTRS          32u
#define RDNA4X_V4_MAX_PUSH_BYTES        256u
#define RDNA4X_V4_ARG_TABLE_ALIGN        16u
#define RDNA4X_V4_ARG_INLINE_CHUNK   262144u
#define RDNA4X_V4_LEVEL_RUN              16u

/* Bump sub-allocator for 16-byte-aligned ABI v4 ArgumentTable spill slices inside a shared
 * command-buffer upload ring. Returns 1 on success (updating *ioUsed) or 0 when the slice
 * does not fit / inputs are invalid (leaving *ioUsed unchanged so callers allocate a new
 * ring chunk or fall back to a dedicated buffer). */
static inline int rdna4x_v4_arg_bump_alloc(
    size_t *ioUsed,
    size_t cap,
    size_t size,
    size_t align,
    uint64_t baseGpuAddr,
    size_t *outOffset,
    uint64_t *outGpuAddr)
{
    if (!ioUsed || !outOffset || !outGpuAddr) return 0;
    if (size == 0u || baseGpuAddr == 0ull) return 0;
    if (align < RDNA4X_V4_ARG_TABLE_ALIGN || (align & (align - 1u)) != 0u) return 0;
    if ((baseGpuAddr & (uint64_t)(align - 1u)) != 0ull) return 0;
    const size_t mask = align - 1u;
    const size_t cur = *ioUsed;
    if (cur > SIZE_MAX - mask) return 0;
    const size_t aligned = (cur + mask) & ~mask;
    if (aligned > cap || size > cap - aligned) return 0;
    if ((uint64_t)aligned > UINT64_MAX - baseGpuAddr) return 0;
    *ioUsed = aligned + size;
    *outOffset = aligned;
    *outGpuAddr = baseGpuAddr + (uint64_t)aligned;
    return 1;
}

/* Slot classes matching crates/garnet-m2vrt metadata contract */
#define RDNA4X_V4_SLOT_BUFFER   0u
#define RDNA4X_V4_SLOT_TEXTURE  1u
#define RDNA4X_V4_SLOT_SAMPLER  2u

/* Set-0 descriptor binding source kinds matching crates/garnet-m2vrt metadata */
#define RDNA4X_V4_SET0_SRC_BUFFER 1u
#define RDNA4X_V4_SET0_SRC_AS     2u
#define RDNA4X_V4_SET0_SRC_INPUT  3u
#define RDNA4X_V4_SET0_SRC_OTHER  4u

/* PushField kind IDs matching crates/garnet-m2vrt metadata */
#define RDNA4X_V4_PF_UNKNOWN             0u
#define RDNA4X_V4_PF_ARG_TABLE_ADDR      1u
#define RDNA4X_V4_PF_SLOT_GUEST_BASE     2u
#define RDNA4X_V4_PF_SLOT_BOUNDS         3u
#define RDNA4X_V4_PF_SLOT_BIND_OFFSET    4u
#define RDNA4X_V4_PF_ZERO_ADDRESS        5u
#define RDNA4X_V4_PF_PRIVATE_ARENA_ADDR  6u
#define RDNA4X_V4_PF_DISPATCH_REGION     7u
#define RDNA4X_V4_PF_STAGE_IN_REGION     8u
#define RDNA4X_V4_PF_TEX_LEVELS          9u
#define RDNA4X_V4_PF_TEX_LEVEL_BASE     10u
#define RDNA4X_V4_PF_TEX_INT_CHANNELS   11u
#define RDNA4X_V4_PF_BICUBIC_TEXELS     12u
#define RDNA4X_V4_PF_CONSTEXPR_SAMPLER  13u
#define RDNA4X_V4_PF_VBUF_STRIDE        14u
#define RDNA4X_V4_PF_VIEWPORT_COUNT     15u
#define RDNA4X_V4_PF_RT_ARRAY_LEN       16u
#define RDNA4X_V4_PF_STENCIL_BIT        17u
#define RDNA4X_V4_PF_ALPHA_TEST_REF     18u
#define RDNA4X_V4_PF_FETCHED_COLOR      19u
#define RDNA4X_V4_PF_INSTANCE_COUNT     20u
#define RDNA4X_V4_PF_STAGE_IN_STRIDE    21u
#define RDNA4X_V4_PF_INDIRECT_RANGE     22u
#define RDNA4X_V4_PF_INDIRECT_SEQUENCE  23u
#define RDNA4X_V4_PF_INDIRECT_BASE      24u
#define RDNA4X_V4_PF_BASE_VTX_INST      25u
#define RDNA4X_V4_PF_AMP_ID             26u
#define RDNA4X_V4_PF_AMP_LAYER_OFF      27u
#define RDNA4X_V4_PF_AMP_VP_OFF         28u
#define RDNA4X_V4_PF_DEPTH_CLAMP_RANGE  29u
#define RDNA4X_V4_PF_HALF_BLEND_COLOR   30u
#define RDNA4X_V4_PF_TAIL_WORD          31u
#define RDNA4X_V4_PF_RT_SIDECAR_ADDR    32u
#define RDNA4X_V4_PF_LOG_BUFFER_ADDR    33u
#define RDNA4X_V4_PF_REPLAY_REGION_ADDR 34u

/* RADV Rev 1 VK_AMDX_multi_level_acceleration_structure pipeline create flags2 constants. */
#define RDNA4X_VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO 1000470005u
#define RDNA4X_VK_PIPELINE_CREATE_2_RT_ALLOW_MLAS_AMDX               (UINT64_C(1) << 47)
#define RDNA4X_VK_STYPE_PD_MLAS_FEATURES_AMDX                        1000648000u

/* Extended SpecKey kind IDs (0..9 match rdna4x_v4_spec_key_kind_t above). */
#define RDNA4X_V4_SPEC_SAMPLE_COUNT      10u
#define RDNA4X_V4_SPEC_AMP_COUNT         11u
#define RDNA4X_V4_SPEC_SPARSE_TEXTURE    12u
#define RDNA4X_V4_SPEC_TEXTURE_SWIZZLE   13u
#define RDNA4X_V4_SPEC_CONSTANT_LANES    14u
#define RDNA4X_V4_SPEC_SAMPLER_MIN_LEVEL 15u
#define RDNA4X_V4_SPEC_OTHER             16u

typedef struct {
    uint32_t binding;
    uint32_t vk_type;
    uint32_t count;
    uint32_t stage_mask;
    uint32_t source_kind;
    uint32_t slot_stage;
    uint32_t slot_index;
} rdna4x_v4_set0_binding_t;

typedef struct {
    uint32_t set1_binding;
    uint32_t mag_filter;
    uint32_t min_filter;
    uint32_t mipmap_mode;
    uint32_t addr_u;
    uint32_t addr_v;
    uint32_t addr_w;
    uint32_t border_color;
    uint32_t compare_enable;
    uint32_t compare_op;
    uint32_t reduction_mode;
    float max_anisotropy;
    float min_lod;
    float max_lod;
    float mip_lod_bias;
} rdna4x_v4_constexpr_sampler_t;

typedef struct {
    uint32_t id;
    uint32_t kind;
    uint32_t index;
    uint32_t default_val;
} rdna4x_v4_stage_spec_t;

typedef struct {
    uint32_t kind;
    uint32_t slot_stage;
    uint32_t slot_class;
    uint32_t slot_index;
    uint32_t in_arg_table;
    uint32_t offset;
    uint32_t size;
} rdna4x_v4_push_entry_t;

typedef struct {
    uint32_t stage;
    uint32_t vk_stage;
    char entry[128];
    uint32_t required_subgroup_size;
    uint32_t require_full_subgroups;
    uint32_t allow_varying_subgroup_size;
    uint32_t argument_table_size;
    uint32_t has_tail_word;
    uint32_t tail_word;
    uint32_t push_offset;
    uint32_t push_size;
    uint32_t has_log_dict;
    rdna4x_v4_stage_spec_t spec[RDNA4X_V4_MAX_SPEC];
    uint32_t nspec;
    rdna4x_v4_push_entry_t push[RDNA4X_V4_MAX_PUSH_FIELDS];
    uint32_t npush;
} rdna4x_v4_stage_plan_t;

typedef struct {
    uint32_t binding;
    uint32_t buffer_index;
    uint32_t stride;
    uint32_t per_instance;
    uint32_t dynamic_stride;
} rdna4x_v4_vtx_binding_t;

typedef struct {
    uint32_t location;
    uint32_t binding;
    uint32_t vk_format;
    uint32_t offset;
} rdna4x_v4_vtx_attr_t;

typedef struct rdna4x_v4_bind_plan {
    uint32_t abi_version;
    uint32_t push_window;
    uint32_t push_range_offset;
    uint32_t push_range_size;
    uint32_t push_stage_mask;
    uint32_t uses_bindless_heap;
    uint32_t binds_kernel_buffers;
    uint32_t private_arena_slot_bytes;
    uint32_t needs_zero_address;
    uint32_t uses_multi_level_rt;
    uint32_t max_rt_levels;
    uint32_t uses_shader_log;
    uint32_t uses_partial_threadgroups;
    uint32_t uses_grid_tiles;
    uint32_t ro_slots;
    rdna4x_v4_set0_binding_t set0[RDNA4X_V4_MAX_SET0];
    uint32_t nset0;
    rdna4x_v4_constexpr_sampler_t constexpr_samplers[RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS];
    uint32_t nconstexpr;
    rdna4x_v4_stage_plan_t stages[RDNA4X_V4_MAX_STAGES];
    uint32_t nstages;
    rdna4x_v4_vtx_binding_t vtx_bindings[RDNA4X_V4_MAX_VTX_BINDINGS];
    uint32_t nvtx_bindings;
    rdna4x_v4_vtx_attr_t vtx_attrs[RDNA4X_V4_MAX_VTX_ATTRS];
    uint32_t nvtx_attrs;
} rdna4x_v4_bind_plan_t;

/* ---- Strict token-aware minimal JSON reader for ABI v4 bind_plan ---- */

typedef struct {
    const char *p;
    const char *end;
} rdna4x_v4_jcur_t;

static inline void rdna4x_v4_jws(rdna4x_v4_jcur_t *c) {
    while (c->p < c->end && (*c->p == ' ' || *c->p == '\t' || *c->p == '\n' || *c->p == '\r'))
        c->p++;
}

static inline int rdna4x_v4_jch(rdna4x_v4_jcur_t *c, char ch) {
    rdna4x_v4_jws(c);
    if (c->p < c->end && *c->p == ch) {
        c->p++;
        return 1;
    }
    return 0;
}

static inline int rdna4x_v4_jstr(rdna4x_v4_jcur_t *c, char *out, size_t cap) {
    rdna4x_v4_jws(c);
    if (c->p >= c->end || *c->p != '"') return 0;
    c->p++;
    size_t n = 0;
    while (c->p < c->end) {
        char ch = *c->p++;
        if (ch == '"') {
            if (out && cap) out[n < cap ? n : cap - 1u] = 0;
            return 1;
        }
        if (ch == '\\') {
            if (c->p >= c->end) return 0;
            char esc = *c->p++;
            switch (esc) {
            case '"': ch = '"'; break;
            case '\\': ch = '\\'; break;
            case '/': ch = '/'; break;
            case 'b': ch = '\b'; break;
            case 'f': ch = '\f'; break;
            case 'n': ch = '\n'; break;
            case 'r': ch = '\r'; break;
            case 't': ch = '\t'; break;
            case 'u':
                if (c->end - c->p < 4) return 0;
                c->p += 4;
                ch = '?';
                break;
            default: return 0;
            }
        }
        if (out && n + 1u < cap) out[n] = ch;
        n++;
    }
    return 0;
}

static inline int rdna4x_v4_ju32(rdna4x_v4_jcur_t *c, uint32_t *out) {
    rdna4x_v4_jws(c);
    if (c->p >= c->end) return 0;
    if (*c->p == 't' && c->end - c->p >= 4 && memcmp(c->p, "true", 4) == 0) {
        c->p += 4;
        if (out) *out = 1u;
        return 1;
    }
    if (*c->p == 'f' && c->end - c->p >= 5 && memcmp(c->p, "false", 5) == 0) {
        c->p += 5;
        if (out) *out = 0u;
        return 1;
    }
    if (*c->p == 'n' && c->end - c->p >= 4 && memcmp(c->p, "null", 4) == 0) {
        c->p += 4;
        if (out) *out = 0u;
        return 1;
    }
    if (!isdigit((unsigned char)*c->p)) return 0;
    uint64_t v = 0;
    while (c->p < c->end && isdigit((unsigned char)*c->p)) {
        v = v * 10u + (uint64_t)(*c->p - '0');
        if (v > UINT32_MAX) return 0;
        c->p++;
    }
    if (out) *out = (uint32_t)v;
    return 1;
}

static inline int rdna4x_v4_jf32(rdna4x_v4_jcur_t *c, float *out) {
    rdna4x_v4_jws(c);
    if (c->p >= c->end) return 0;
    if (*c->p == 'n' && c->end - c->p >= 4 && memcmp(c->p, "null", 4) == 0) {
        c->p += 4;
        if (out) *out = 0.0f;
        return 1;
    }
    char buf[64];
    size_t n = 0;
    while (c->p < c->end && n + 1u < sizeof buf &&
           (isdigit((unsigned char)*c->p) || *c->p == '-' || *c->p == '+' ||
            *c->p == '.' || *c->p == 'e' || *c->p == 'E')) {
        buf[n++] = *c->p++;
    }
    if (n == 0) return 0;
    buf[n] = 0;
    char *ep = NULL;
    float v = strtof(buf, &ep);
    if (ep != buf + n) return 0;
    if (out) *out = v;
    return 1;
}

static inline int rdna4x_v4_jskip(rdna4x_v4_jcur_t *c, int depth) {
    if (depth > 64) return 0;
    rdna4x_v4_jws(c);
    if (c->p >= c->end) return 0;
    char ch = *c->p;
    if (ch == '"') return rdna4x_v4_jstr(c, NULL, 0);
    if (ch == '{') {
        c->p++;
        if (rdna4x_v4_jch(c, '}')) return 1;
        for (;;) {
            if (!rdna4x_v4_jstr(c, NULL, 0) || !rdna4x_v4_jch(c, ':') ||
                !rdna4x_v4_jskip(c, depth + 1))
                return 0;
            if (rdna4x_v4_jch(c, ',')) continue;
            return rdna4x_v4_jch(c, '}');
        }
    }
    if (ch == '[') {
        c->p++;
        if (rdna4x_v4_jch(c, ']')) return 1;
        for (;;) {
            if (!rdna4x_v4_jskip(c, depth + 1)) return 0;
            if (rdna4x_v4_jch(c, ',')) continue;
            return rdna4x_v4_jch(c, ']');
        }
    }
    if (ch == 't' && c->end - c->p >= 4 && memcmp(c->p, "true", 4) == 0) { c->p += 4; return 1; }
    if (ch == 'f' && c->end - c->p >= 5 && memcmp(c->p, "false", 5) == 0) { c->p += 5; return 1; }
    if (ch == 'n' && c->end - c->p >= 4 && memcmp(c->p, "null", 4) == 0) { c->p += 4; return 1; }
    if (ch == '-' || isdigit((unsigned char)ch)) {
        if (*c->p == '-') c->p++;
        if (c->p >= c->end || !isdigit((unsigned char)*c->p)) return 0;
        while (c->p < c->end && (isdigit((unsigned char)*c->p) || *c->p == '.' ||
               *c->p == 'e' || *c->p == 'E' || *c->p == '+' || *c->p == '-'))
            c->p++;
        return 1;
    }
    return 0;
}

static inline int rdna4x_v4_parse_set0_item(rdna4x_v4_jcur_t *c, rdna4x_v4_set0_binding_t *o) {
    memset(o, 0, sizeof *o);
    if (!rdna4x_v4_jch(c, '{')) return 0;
    if (rdna4x_v4_jch(c, '}')) return 1;
    char k[48];
    for (;;) {
        if (!rdna4x_v4_jstr(c, k, sizeof k) || !rdna4x_v4_jch(c, ':')) return 0;
        if (strcmp(k, "binding") == 0) { if (!rdna4x_v4_ju32(c, &o->binding)) return 0; }
        else if (strcmp(k, "vk_type") == 0) { if (!rdna4x_v4_ju32(c, &o->vk_type)) return 0; }
        else if (strcmp(k, "count") == 0) { if (!rdna4x_v4_ju32(c, &o->count)) return 0; }
        else if (strcmp(k, "stage_mask") == 0) { if (!rdna4x_v4_ju32(c, &o->stage_mask)) return 0; }
        else if (strcmp(k, "source_kind") == 0) { if (!rdna4x_v4_ju32(c, &o->source_kind)) return 0; }
        else if (strcmp(k, "slot_stage") == 0) { if (!rdna4x_v4_ju32(c, &o->slot_stage)) return 0; }
        else if (strcmp(k, "slot_index") == 0) { if (!rdna4x_v4_ju32(c, &o->slot_index)) return 0; }
        else if (!rdna4x_v4_jskip(c, 0)) return 0;
        if (rdna4x_v4_jch(c, ',')) continue;
        return rdna4x_v4_jch(c, '}');
    }
}

static inline int rdna4x_v4_parse_csamp_item(rdna4x_v4_jcur_t *c, rdna4x_v4_constexpr_sampler_t *o) {
    memset(o, 0, sizeof *o);
    if (!rdna4x_v4_jch(c, '{')) return 0;
    if (rdna4x_v4_jch(c, '}')) return 1;
    char k[48];
    for (;;) {
        if (!rdna4x_v4_jstr(c, k, sizeof k) || !rdna4x_v4_jch(c, ':')) return 0;
        if (strcmp(k, "set1_binding") == 0) { if (!rdna4x_v4_ju32(c, &o->set1_binding)) return 0; }
        else if (strcmp(k, "mag_filter") == 0) { if (!rdna4x_v4_ju32(c, &o->mag_filter)) return 0; }
        else if (strcmp(k, "min_filter") == 0) { if (!rdna4x_v4_ju32(c, &o->min_filter)) return 0; }
        else if (strcmp(k, "mipmap_mode") == 0) { if (!rdna4x_v4_ju32(c, &o->mipmap_mode)) return 0; }
        else if (strcmp(k, "addr_u") == 0) { if (!rdna4x_v4_ju32(c, &o->addr_u)) return 0; }
        else if (strcmp(k, "addr_v") == 0) { if (!rdna4x_v4_ju32(c, &o->addr_v)) return 0; }
        else if (strcmp(k, "addr_w") == 0) { if (!rdna4x_v4_ju32(c, &o->addr_w)) return 0; }
        else if (strcmp(k, "border_color") == 0) { if (!rdna4x_v4_ju32(c, &o->border_color)) return 0; }
        else if (strcmp(k, "compare_enable") == 0) { if (!rdna4x_v4_ju32(c, &o->compare_enable)) return 0; }
        else if (strcmp(k, "compare_op") == 0) { if (!rdna4x_v4_ju32(c, &o->compare_op)) return 0; }
        else if (strcmp(k, "reduction_mode") == 0) { if (!rdna4x_v4_ju32(c, &o->reduction_mode)) return 0; }
        else if (strcmp(k, "max_anisotropy") == 0) { if (!rdna4x_v4_jf32(c, &o->max_anisotropy)) return 0; }
        else if (strcmp(k, "min_lod") == 0) { if (!rdna4x_v4_jf32(c, &o->min_lod)) return 0; }
        else if (strcmp(k, "max_lod") == 0) { if (!rdna4x_v4_jf32(c, &o->max_lod)) return 0; }
        else if (strcmp(k, "mip_lod_bias") == 0) { if (!rdna4x_v4_jf32(c, &o->mip_lod_bias)) return 0; }
        else if (!rdna4x_v4_jskip(c, 0)) return 0;
        if (rdna4x_v4_jch(c, ',')) continue;
        return rdna4x_v4_jch(c, '}');
    }
}

static inline int rdna4x_v4_parse_spec_item(rdna4x_v4_jcur_t *c, rdna4x_v4_stage_spec_t *o) {
    memset(o, 0, sizeof *o);
    if (!rdna4x_v4_jch(c, '{')) return 0;
    if (rdna4x_v4_jch(c, '}')) return 1;
    char k[48];
    for (;;) {
        if (!rdna4x_v4_jstr(c, k, sizeof k) || !rdna4x_v4_jch(c, ':')) return 0;
        if (strcmp(k, "id") == 0) { if (!rdna4x_v4_ju32(c, &o->id)) return 0; }
        else if (strcmp(k, "kind") == 0) { if (!rdna4x_v4_ju32(c, &o->kind)) return 0; }
        else if (strcmp(k, "index") == 0) { if (!rdna4x_v4_ju32(c, &o->index)) return 0; }
        else if (strcmp(k, "default_val") == 0) { if (!rdna4x_v4_ju32(c, &o->default_val)) return 0; }
        else if (!rdna4x_v4_jskip(c, 0)) return 0;
        if (rdna4x_v4_jch(c, ',')) continue;
        return rdna4x_v4_jch(c, '}');
    }
}

static inline int rdna4x_v4_parse_push_item(rdna4x_v4_jcur_t *c, rdna4x_v4_push_entry_t *o) {
    memset(o, 0, sizeof *o);
    if (!rdna4x_v4_jch(c, '{')) return 0;
    if (rdna4x_v4_jch(c, '}')) return 1;
    char k[48];
    for (;;) {
        if (!rdna4x_v4_jstr(c, k, sizeof k) || !rdna4x_v4_jch(c, ':')) return 0;
        if (strcmp(k, "kind") == 0) { if (!rdna4x_v4_ju32(c, &o->kind)) return 0; }
        else if (strcmp(k, "slot_stage") == 0) { if (!rdna4x_v4_ju32(c, &o->slot_stage)) return 0; }
        else if (strcmp(k, "slot_class") == 0) { if (!rdna4x_v4_ju32(c, &o->slot_class)) return 0; }
        else if (strcmp(k, "slot_index") == 0) { if (!rdna4x_v4_ju32(c, &o->slot_index)) return 0; }
        else if (strcmp(k, "in_arg_table") == 0) { if (!rdna4x_v4_ju32(c, &o->in_arg_table)) return 0; }
        else if (strcmp(k, "offset") == 0) { if (!rdna4x_v4_ju32(c, &o->offset)) return 0; }
        else if (strcmp(k, "size") == 0) { if (!rdna4x_v4_ju32(c, &o->size)) return 0; }
        else if (!rdna4x_v4_jskip(c, 0)) return 0;
        if (rdna4x_v4_jch(c, ',')) continue;
        return rdna4x_v4_jch(c, '}');
    }
}

static inline int rdna4x_v4_parse_stage_item(rdna4x_v4_jcur_t *c, rdna4x_v4_stage_plan_t *o) {
    memset(o, 0, sizeof *o);
    if (!rdna4x_v4_jch(c, '{')) return 0;
    if (rdna4x_v4_jch(c, '}')) return 1;
    char k[48];
    for (;;) {
        if (!rdna4x_v4_jstr(c, k, sizeof k) || !rdna4x_v4_jch(c, ':')) return 0;
        if (strcmp(k, "stage") == 0) { if (!rdna4x_v4_ju32(c, &o->stage)) return 0; }
        else if (strcmp(k, "vk_stage") == 0) { if (!rdna4x_v4_ju32(c, &o->vk_stage)) return 0; }
        else if (strcmp(k, "entry") == 0) { if (!rdna4x_v4_jstr(c, o->entry, sizeof o->entry)) return 0; }
        else if (strcmp(k, "required_subgroup_size") == 0) { if (!rdna4x_v4_ju32(c, &o->required_subgroup_size)) return 0; }
        else if (strcmp(k, "require_full_subgroups") == 0) { if (!rdna4x_v4_ju32(c, &o->require_full_subgroups)) return 0; }
        else if (strcmp(k, "allow_varying_subgroup_size") == 0) { if (!rdna4x_v4_ju32(c, &o->allow_varying_subgroup_size)) return 0; }
        else if (strcmp(k, "argument_table_size") == 0) { if (!rdna4x_v4_ju32(c, &o->argument_table_size)) return 0; }
        else if (strcmp(k, "has_tail_word") == 0) { if (!rdna4x_v4_ju32(c, &o->has_tail_word)) return 0; }
        else if (strcmp(k, "tail_word") == 0) { if (!rdna4x_v4_ju32(c, &o->tail_word)) return 0; }
        else if (strcmp(k, "push_offset") == 0) { if (!rdna4x_v4_ju32(c, &o->push_offset)) return 0; }
        else if (strcmp(k, "push_size") == 0) { if (!rdna4x_v4_ju32(c, &o->push_size)) return 0; }
        else if (strcmp(k, "spec") == 0) {
            if (!rdna4x_v4_jch(c, '[')) return 0;
            if (!rdna4x_v4_jch(c, ']')) {
                for (;;) {
                    if (o->nspec >= RDNA4X_V4_MAX_SPEC) return 0;
                    if (!rdna4x_v4_parse_spec_item(c, &o->spec[o->nspec++])) return 0;
                    if (rdna4x_v4_jch(c, ',')) continue;
                    if (!rdna4x_v4_jch(c, ']')) return 0;
                    break;
                }
            }
        } else if (strcmp(k, "push") == 0) {
            if (!rdna4x_v4_jch(c, '[')) return 0;
            if (!rdna4x_v4_jch(c, ']')) {
                for (;;) {
                    if (o->npush >= RDNA4X_V4_MAX_PUSH_FIELDS) return 0;
                    if (!rdna4x_v4_parse_push_item(c, &o->push[o->npush++])) return 0;
                    if (rdna4x_v4_jch(c, ',')) continue;
                    if (!rdna4x_v4_jch(c, ']')) return 0;
                    break;
                }
            }
        } else if (strcmp(k, "log_dict") == 0) {
            o->has_log_dict = 1u;
            if (!rdna4x_v4_jskip(c, 0)) return 0;
        } else if (!rdna4x_v4_jskip(c, 0)) return 0;
        if (rdna4x_v4_jch(c, ',')) continue;
        return rdna4x_v4_jch(c, '}');
    }
}

static inline int rdna4x_v4_parse_vb_item(rdna4x_v4_jcur_t *c, rdna4x_v4_vtx_binding_t *o) {
    memset(o, 0, sizeof *o);
    if (!rdna4x_v4_jch(c, '{')) return 0;
    if (rdna4x_v4_jch(c, '}')) return 1;
    char k[48];
    for (;;) {
        if (!rdna4x_v4_jstr(c, k, sizeof k) || !rdna4x_v4_jch(c, ':')) return 0;
        if (strcmp(k, "binding") == 0) { if (!rdna4x_v4_ju32(c, &o->binding)) return 0; }
        else if (strcmp(k, "buffer_index") == 0) { if (!rdna4x_v4_ju32(c, &o->buffer_index)) return 0; }
        else if (strcmp(k, "stride") == 0) { if (!rdna4x_v4_ju32(c, &o->stride)) return 0; }
        else if (strcmp(k, "per_instance") == 0) { if (!rdna4x_v4_ju32(c, &o->per_instance)) return 0; }
        else if (strcmp(k, "dynamic_stride") == 0) { if (!rdna4x_v4_ju32(c, &o->dynamic_stride)) return 0; }
        else if (!rdna4x_v4_jskip(c, 0)) return 0;
        if (rdna4x_v4_jch(c, ',')) continue;
        return rdna4x_v4_jch(c, '}');
    }
}

static inline int rdna4x_v4_parse_va_item(rdna4x_v4_jcur_t *c, rdna4x_v4_vtx_attr_t *o) {
    memset(o, 0, sizeof *o);
    if (!rdna4x_v4_jch(c, '{')) return 0;
    if (rdna4x_v4_jch(c, '}')) return 1;
    char k[48];
    for (;;) {
        if (!rdna4x_v4_jstr(c, k, sizeof k) || !rdna4x_v4_jch(c, ':')) return 0;
        if (strcmp(k, "location") == 0) { if (!rdna4x_v4_ju32(c, &o->location)) return 0; }
        else if (strcmp(k, "binding") == 0) { if (!rdna4x_v4_ju32(c, &o->binding)) return 0; }
        else if (strcmp(k, "vk_format") == 0) { if (!rdna4x_v4_ju32(c, &o->vk_format)) return 0; }
        else if (strcmp(k, "offset") == 0) { if (!rdna4x_v4_ju32(c, &o->offset)) return 0; }
        else if (!rdna4x_v4_jskip(c, 0)) return 0;
        if (rdna4x_v4_jch(c, ',')) continue;
        return rdna4x_v4_jch(c, '}');
    }
}

static inline int rdna4x_v4_parse_bind_plan_obj(rdna4x_v4_jcur_t *c, rdna4x_v4_bind_plan_t *out) {
    if (!rdna4x_v4_jch(c, '{')) return 0;
    if (rdna4x_v4_jch(c, '}')) return 1;
    char k[48];
    for (;;) {
        if (!rdna4x_v4_jstr(c, k, sizeof k) || !rdna4x_v4_jch(c, ':')) return 0;
        if (strcmp(k, "push_window") == 0) { if (!rdna4x_v4_ju32(c, &out->push_window)) return 0; }
        else if (strcmp(k, "push_range_offset") == 0) { if (!rdna4x_v4_ju32(c, &out->push_range_offset)) return 0; }
        else if (strcmp(k, "push_range_size") == 0) { if (!rdna4x_v4_ju32(c, &out->push_range_size)) return 0; }
        else if (strcmp(k, "push_stage_mask") == 0) { if (!rdna4x_v4_ju32(c, &out->push_stage_mask)) return 0; }
        else if (strcmp(k, "uses_bindless_heap") == 0) { if (!rdna4x_v4_ju32(c, &out->uses_bindless_heap)) return 0; }
        else if (strcmp(k, "binds_kernel_buffers") == 0) { if (!rdna4x_v4_ju32(c, &out->binds_kernel_buffers)) return 0; }
        else if (strcmp(k, "private_arena_slot_bytes") == 0) { if (!rdna4x_v4_ju32(c, &out->private_arena_slot_bytes)) return 0; }
        else if (strcmp(k, "needs_zero_address") == 0) { if (!rdna4x_v4_ju32(c, &out->needs_zero_address)) return 0; }
        else if (strcmp(k, "uses_multi_level_rt") == 0) { if (!rdna4x_v4_ju32(c, &out->uses_multi_level_rt)) return 0; }
        else if (strcmp(k, "max_rt_levels") == 0) { if (!rdna4x_v4_ju32(c, &out->max_rt_levels)) return 0; }
        else if (strcmp(k, "uses_partial_threadgroups") == 0) { if (!rdna4x_v4_ju32(c, &out->uses_partial_threadgroups)) return 0; }
        else if (strcmp(k, "uses_grid_tiles") == 0) { if (!rdna4x_v4_ju32(c, &out->uses_grid_tiles)) return 0; }
        else if (strcmp(k, "set0") == 0) {
            if (!rdna4x_v4_jch(c, '[')) return 0;
            if (!rdna4x_v4_jch(c, ']')) {
                for (;;) {
                    if (out->nset0 >= RDNA4X_V4_MAX_SET0) return 0;
                    if (!rdna4x_v4_parse_set0_item(c, &out->set0[out->nset0++])) return 0;
                    if (rdna4x_v4_jch(c, ',')) continue;
                    if (!rdna4x_v4_jch(c, ']')) return 0;
                    break;
                }
            }
        } else if (strcmp(k, "constexpr_samplers") == 0) {
            if (!rdna4x_v4_jch(c, '[')) return 0;
            if (!rdna4x_v4_jch(c, ']')) {
                for (;;) {
                    if (out->nconstexpr >= RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS) return 0;
                    if (!rdna4x_v4_parse_csamp_item(c, &out->constexpr_samplers[out->nconstexpr++])) return 0;
                    if (rdna4x_v4_jch(c, ',')) continue;
                    if (!rdna4x_v4_jch(c, ']')) return 0;
                    break;
                }
            }
        } else if (strcmp(k, "stages") == 0) {
            if (!rdna4x_v4_jch(c, '[')) return 0;
            if (!rdna4x_v4_jch(c, ']')) {
                for (;;) {
                    if (out->nstages >= RDNA4X_V4_MAX_STAGES) return 0;
                    if (!rdna4x_v4_parse_stage_item(c, &out->stages[out->nstages++])) return 0;
                    if (rdna4x_v4_jch(c, ',')) continue;
                    if (!rdna4x_v4_jch(c, ']')) return 0;
                    break;
                }
            }
        } else if (strcmp(k, "vertex_bindings") == 0) {
            if (!rdna4x_v4_jch(c, '[')) return 0;
            if (!rdna4x_v4_jch(c, ']')) {
                for (;;) {
                    if (out->nvtx_bindings >= RDNA4X_V4_MAX_VTX_BINDINGS) return 0;
                    if (!rdna4x_v4_parse_vb_item(c, &out->vtx_bindings[out->nvtx_bindings++])) return 0;
                    if (rdna4x_v4_jch(c, ',')) continue;
                    if (!rdna4x_v4_jch(c, ']')) return 0;
                    break;
                }
            }
        } else if (strcmp(k, "vertex_attributes") == 0) {
            if (!rdna4x_v4_jch(c, '[')) return 0;
            if (!rdna4x_v4_jch(c, ']')) {
                for (;;) {
                    if (out->nvtx_attrs >= RDNA4X_V4_MAX_VTX_ATTRS) return 0;
                    if (!rdna4x_v4_parse_va_item(c, &out->vtx_attrs[out->nvtx_attrs++])) return 0;
                    if (rdna4x_v4_jch(c, ',')) continue;
                    if (!rdna4x_v4_jch(c, ']')) return 0;
                    break;
                }
            }
        } else if (strcmp(k, "log_dict") == 0 || strcmp(k, "log_dicts") == 0) {
            out->uses_shader_log = 1u;
            if (!rdna4x_v4_jskip(c, 0)) return 0;
        } else if (!rdna4x_v4_jskip(c, 0)) return 0;
        if (rdna4x_v4_jch(c, ',')) continue;
        return rdna4x_v4_jch(c, '}');
    }
}

/* Parse ABI v4 .meta.json into rdna4x_v4_bind_plan_t. Fails closed on ABI != 4 or missing bind_plan. */
static inline int rdna4x_v4_bind_plan_parse(
    const char *json, size_t len,
    rdna4x_v4_bind_plan_t *out,
    char *err, size_t errn)
{
    if (err && errn) err[0] = 0;
    if (!json || len < 2u || !out) {
        if (err && errn) snprintf(err, errn, "empty ABI v4 metadata JSON");
        return -1;
    }
    memset(out, 0, sizeof *out);
    rdna4x_v4_jcur_t cur = { json, json + len };
    if (!rdna4x_v4_jch(&cur, '{')) {
        if (err && errn) snprintf(err, errn, "ABI v4 metadata is not a JSON object");
        return -1;
    }
    int sawPlan = 0;
    if (!rdna4x_v4_jch(&cur, '}')) {
        char key[64];
        for (;;) {
            if (!rdna4x_v4_jstr(&cur, key, sizeof key) || !rdna4x_v4_jch(&cur, ':')) {
                if (err && errn) snprintf(err, errn, "malformed ABI v4 metadata JSON");
                return -1;
            }
            if (strcmp(key, "abi_version") == 0) {
                if (!rdna4x_v4_ju32(&cur, &out->abi_version)) {
                    if (err && errn) snprintf(err, errn, "invalid abi_version in v4 metadata");
                    return -1;
                }
            } else if (strcmp(key, "bind_plan") == 0) {
                if (!rdna4x_v4_parse_bind_plan_obj(&cur, out)) {
                    if (err && errn) snprintf(err, errn, "invalid bind_plan in v4 metadata");
                    return -1;
                }
                sawPlan = 1;
            } else if (strcmp(key, "log_dict") == 0 || strcmp(key, "log_dicts") == 0) {
                out->uses_shader_log = 1u;
                if (!rdna4x_v4_jskip(&cur, 0)) {
                    if (err && errn) snprintf(err, errn, "malformed field '%s' in v4 metadata", key);
                    return -1;
                }
            } else if (!rdna4x_v4_jskip(&cur, 0)) {
                if (err && errn) snprintf(err, errn, "malformed field '%s' in v4 metadata", key);
                return -1;
            }
            if (rdna4x_v4_jch(&cur, ',')) continue;
            if (!rdna4x_v4_jch(&cur, '}')) {
                if (err && errn) snprintf(err, errn, "unterminated ABI v4 metadata JSON");
                return -1;
            }
            break;
        }
    }
    if (out->abi_version != RDNA4X_V4_ABI_VERSION || !sawPlan || out->nstages == 0u) {
        if (err && errn) snprintf(err, errn, "v4 metadata missing bind_plan or bad abi_version=%u", out->abi_version);
        return -1;
    }
    if (out->push_window == 0u || out->push_window > RDNA4X_V4_MAX_PUSH_BYTES) {
        if (err && errn) snprintf(err, errn, "v4 push_window %u out of range", out->push_window);
        return -1;
    }
    for (uint32_t s = 0u; s < out->nstages && !out->uses_shader_log; s++) {
        if (out->stages[s].has_log_dict) {
            out->uses_shader_log = 1u;
            break;
        }
        for (uint32_t p = 0u; p < out->stages[s].npush; p++) {
            if (out->stages[s].push[p].kind == RDNA4X_V4_PF_LOG_BUFFER_ADDR) {
                out->uses_shader_log = 1u;
                break;
            }
        }
    }
    return 0;
}

/* Returns 1 if json is a valid ABI v4 metadata object (or WMMA matmul2d metadata when allowWmma != 0).
 * Rejects legacy ABI v3 metadata and malformed JSON cleanly as a cache miss. */
static inline int rdna4x_v4_meta_is_compatible(const char *json, size_t len, int allowWmma)
{
    if (!json || len < 2u) return 0;
    rdna4x_v4_bind_plan_t *plan = (rdna4x_v4_bind_plan_t *)malloc(sizeof(*plan));
    if (!plan) return 0;
    const int parsed = (rdna4x_v4_bind_plan_parse(json, len, plan, NULL, 0) == 0);
    free(plan);
    if (parsed) return 1;
    if (!allowWmma) return 0;
    rdna4x_v4_jcur_t cur = { json, json + len };
    if (!rdna4x_v4_jch(&cur, '{')) return 0;
    int sawWmma = 0, sawTm = 0;
    if (!rdna4x_v4_jch(&cur, '}')) {
        char key[64];
        for (;;) {
            if (!rdna4x_v4_jstr(&cur, key, sizeof key) || !rdna4x_v4_jch(&cur, ':')) return 0;
            if (strcmp(key, "wmma") == 0) sawWmma = 1;
            else if (strcmp(key, "tensor_matrix") == 0) sawTm = 1;
            if (!rdna4x_v4_jskip(&cur, 0)) return 0;
            if (rdna4x_v4_jch(&cur, ',')) continue;
            if (!rdna4x_v4_jch(&cur, '}')) return 0;
            break;
        }
    }
    return (sawWmma && sawTm) ? 1 : 0;
}

static inline const rdna4x_v4_stage_plan_t *rdna4x_v4_find_stage(
    const rdna4x_v4_bind_plan_t *plan, uint32_t stage)
{
    if (!plan) return NULL;
    for (uint32_t i = 0; i < plan->nstages; i++) {
        if (plan->stages[i].stage == stage) return &plan->stages[i];
    }
    return NULL;
}

/* ---- DispatchRegion packing (matches crates/metal2vulkan/src/lower/dispatch.rs) ---- */

static inline int rdna4x_v4_pack_dispatch_region(
    uint8_t out[32],
    const uint32_t firstGroup[3],
    const uint32_t local[3],
    const uint32_t gridThreads[3],
    uint32_t flags)
{
    if (!out || !local || !local[0] || !local[1] || !local[2]) return -1;
    if (local[0] > 1024u || local[1] > 1024u || local[2] > 1024u) return -1;
    uint32_t w[8];
    w[0] = firstGroup ? firstGroup[0] : 0u;
    w[1] = firstGroup ? firstGroup[1] : 0u;
    w[2] = firstGroup ? firstGroup[2] : 0u;
    w[3] = (local[0] - 1u) | ((local[1] - 1u) << 10) | ((local[2] - 1u) << 20);
    w[4] = gridThreads ? gridThreads[0] : 0u;
    w[5] = gridThreads ? gridThreads[1] : 0u;
    w[6] = gridThreads ? gridThreads[2] : 0u;
    w[7] = flags;
    memcpy(out, w, sizeof w);
    return 0;
}

static inline uint64_t gm_div_ceil_u64(uint64_t n, uint64_t d) {
    return n == 0ull ? 0ull : 1ull + (n - 1ull) / d;
}

/* Pick a 256-thread tile shape covering `threads` with minimal over-launch (matches lower/dispatch.rs::grid_tile). */
static inline void gm_grid_tile(const uint32_t threads[3], uint32_t out[3]) {
    if (!threads || !out) return;
    enum { BITS = 8u };
    const int rows = threads[1] >= 2u;
    uint32_t tz[3];
    for (uint32_t d = 0u; d < 3u; ++d) {
        uint32_t t = threads[d] ? (uint32_t)__builtin_ctz(threads[d]) : BITS;
        tz[d] = t < BITS ? t : BITS;
    }
    if (tz[0] + tz[1] + tz[2] >= BITS) {
        uint32_t xy_tz = tz[0] + tz[1];
        uint32_t c = (BITS > xy_tz) ? (BITS - xy_tz) : 0u;
        uint32_t r = BITS - c;
        uint32_t lo = r - (tz[0] < r ? tz[0] : r);
        uint32_t hi = (tz[1] < r ? tz[1] : r);
        uint32_t b = rows ? (1u < lo ? lo : (1u > hi ? hi : 1u)) : lo;
        out[0] = 1u << (r - b);
        out[1] = 1u << b;
        out[2] = 1u << c;
        return;
    }
    uint32_t bl[3];
    for (uint32_t d = 0u; d < 3u; ++d) {
        uint32_t n = threads[d];
        bl[d] = (n <= 1u) ? 0u : (32u - (uint32_t)__builtin_clz(n - 1u));
    }
    if (bl[0] + bl[1] + bl[2] <= BITS) {
        uint32_t lo = bl[1];
        uint32_t hi = BITS - bl[2] - bl[0];
        uint32_t b = rows ? (1u < lo ? lo : (1u > hi ? hi : 1u)) : lo;
        out[0] = 1u << (BITS - bl[2] - b);
        out[1] = 1u << b;
        out[2] = 1u << bl[2];
        return;
    }
    __extension__ typedef unsigned __int128 gm_u128_t;
    const uint64_t xy = (uint64_t)threads[0] * (uint64_t)threads[1];
    uint32_t best[3] = { 0u, 0u, 0u };
    gm_u128_t fewest_tiles = ~(gm_u128_t)0;
    gm_u128_t fewest_partly = ~(gm_u128_t)0;
    for (uint32_t c = 0u; c <= BITS; ++c) {
        uint64_t tz_cnt = gm_div_ceil_u64((uint64_t)threads[2], 1ull << c);
        uint64_t wz_cnt = (uint64_t)threads[2] >> c;
        uint32_t rest = BITS - c;
        if ((gm_u128_t)tz_cnt * (gm_u128_t)gm_div_ceil_u64(xy, 1ull << rest) > fewest_tiles) {
            continue;
        }
        for (uint32_t step = 0u; step <= rest; ++step) {
            uint32_t b = (rows && rest > 0u && step <= 1u) ? (1u - step) : step;
            uint32_t a = rest - b;
            uint64_t tx = gm_div_ceil_u64((uint64_t)threads[0], 1ull << a);
            uint64_t wx = (uint64_t)threads[0] >> a;
            uint64_t ty = gm_div_ceil_u64((uint64_t)threads[1], 1ull << b);
            uint64_t wy = (uint64_t)threads[1] >> b;
            gm_u128_t tiles = ((gm_u128_t)tx * (gm_u128_t)ty) * (gm_u128_t)tz_cnt;
            if (tiles > fewest_tiles) continue;
            gm_u128_t partly = tiles - ((gm_u128_t)wx * (gm_u128_t)wy) * (gm_u128_t)wz_cnt;
            if (tiles < fewest_tiles || (tiles == fewest_tiles && partly < fewest_partly)) {
                best[0] = a;
                best[1] = b;
                best[2] = c;
                fewest_tiles = tiles;
                fewest_partly = partly;
            }
        }
    }
    out[0] = 1u << best[0];
    out[1] = 1u << best[1];
    out[2] = 1u << best[2];
}

static inline void rdna4x_v4_pack_stage_in_region(
    uint8_t out[32],
    uint32_t ox, uint32_t oy, uint32_t oz,
    uint32_t sx, uint32_t sy, uint32_t sz)
{
    if (!out) return;
    const uint32_t w[8] = { ox, oy, oz, 0u, sx, sy, sz, 0u };
    memcpy(out, w, sizeof w);
}

/* Pure-C fallback for gm2vrt_desc_int_channels (matches metal2vulkan::metal::format::integer_channels_word). */
static inline uint32_t rdna4x_v4_int_channels_fallback(uint32_t mtlPixelFormat) {
    switch (mtlPixelFormat) {
    /* 8-bit integer formats: R8/RG8/RGB8/RGBA8/RGBX8 Uint/Sint -> (32 - 8) = 24 per channel. */
    case 13u: case 14u: case 33u: case 34u: case 47u: case 48u:
    case 73u: case 74u: case 303u: case 304u:
        return 0x18181818u;
    /* 16-bit integer formats: R16/RG16/RGB16/RGBA16/RGBX16 Uint/Sint -> (32 - 16) = 16 per channel. */
    case 23u: case 24u: case 63u: case 64u: case 97u: case 98u:
    case 113u: case 114u: case 313u: case 314u:
        return 0x10101010u;
    /* RGB10A2Uint: [10, 10, 10, 2] -> shifts [22, 22, 22, 30]. */
    case 91u:
        return 0x1E161616u;
    default:
        return 0u;
    }
}

/* Pure-C fallback for gm2vrt_desc_bicubic_texels (matches metal2vulkan::metal::format::bicubic_texels_word).
 * Returns RDNA4X_V4_BICUBIC_TEXELS_UNBOUND when mtlPixelFormat == 0, or 0 for unsupported/sRGB/invalid swizzle. */
static inline uint32_t rdna4x_v4_bicubic_texels_fallback(uint32_t mtlPixelFormat, uint32_t swzPacked) {
    if (mtlPixelFormat == 0u) return RDNA4X_V4_BICUBIC_TEXELS_UNBOUND;
    const uint8_t sw[4] = {
        (uint8_t)(swzPacked & 0xffu),
        (uint8_t)((swzPacked >> 8) & 0xffu),
        (uint8_t)((swzPacked >> 16) & 0xffu),
        (uint8_t)((swzPacked >> 24) & 0xffu),
    };
    if (sw[0] > 5u || sw[1] > 5u || sw[2] > 5u || sw[3] > 5u) return 0u;

    const uint32_t fLinear = 1u << 0;
    const uint32_t fUnorm  = 1u << 1;
    const uint32_t fSnorm  = 1u << 2;
    const uint32_t fHalf   = 1u << 3;
    const uint32_t fExact  = 1u << 8;
    const uint32_t fWide16 = 1u << 9;
    const uint32_t exact8u = fUnorm | fExact;
    const uint32_t exact16u = exact8u | fWide16;
    const uint32_t exact8s = fSnorm | fExact;
    const uint32_t exact16s = exact8s | fWide16;

    uint32_t flags = 0u, channels = 0u;
    switch (mtlPixelFormat) {
    case 55u: case 252u: flags = fLinear; channels = 0x1u; break;  /* R32Float, Depth32Float */
    case 105u:           flags = fLinear; channels = 0x3u; break;  /* RG32Float */
    case 325u:           flags = fLinear; channels = 0x7u; break;  /* RGBX32Float */
    case 125u:           flags = fLinear; channels = 0xfu; break;  /* RGBA32Float */
    case 10u:            flags = exact8u; channels = 0x1u; break;  /* R8Unorm */
    case 30u:            flags = exact8u; channels = 0x3u; break;  /* RG8Unorm */
    case 1u:             flags = exact8u; channels = 0x8u; break;  /* A8Unorm */
    case 70u: case 80u:  flags = exact8u; channels = 0xfu; break;  /* RGBA8Unorm, BGRA8Unorm */
    case 300u: case 240u: case 241u: flags = exact8u; channels = 0x7u; break; /* RGBX8Unorm, GBGR422, BGRG422 */
    case 20u:            flags = exact16u; channels = 0x1u; break; /* R16Unorm */
    case 60u:            flags = exact16u; channels = 0x3u; break; /* RG16Unorm */
    case 110u:           flags = exact16u; channels = 0xfu; break; /* RGBA16Unorm */
    case 250u:           flags = fUnorm; channels = 0x1u; break;   /* Depth16Unorm */
    case 40u:            flags = fUnorm; channels = 0x7u; break;   /* B5G6R5Unorm */
    case 41u: case 42u: case 43u: case 90u: case 94u:              /* A1BGR5, ABGR4, BGR5A1, RGB10A2, BGR10A2 */
        flags = fUnorm; channels = 0xfu; break;
    case 12u:            flags = exact8s; channels = 0x1u; break;  /* R8Snorm */
    case 32u:            flags = exact8s; channels = 0x3u; break;  /* RG8Snorm */
    case 302u:           flags = exact8s; channels = 0x7u; break;  /* RGBX8Snorm */
    case 72u:            flags = exact8s; channels = 0xfu; break;  /* RGBA8Snorm */
    case 22u:            flags = exact16s; channels = 0x1u; break; /* R16Snorm */
    case 62u:            flags = exact16s; channels = 0x3u; break; /* RG16Snorm */
    case 112u:           flags = exact16s; channels = 0xfu; break; /* RGBA16Snorm */
    case 25u:            flags = fHalf; channels = 0x1u; break;    /* R16Float */
    case 65u:            flags = fHalf; channels = 0x3u; break;    /* RG16Float */
    case 92u: case 93u: case 315u: flags = fHalf; channels = 0x7u; break; /* RG11B10F, RGB9E5F, RGBX16F */
    case 115u:           flags = fHalf; channels = 0xfu; break;    /* RGBA16Float */
    default:
        return 0u; /* sRGB, integer, compressed, extended-range, or unknown */
    }
    static const uint8_t bcol[3][4] = {
        { 0u, 0u, 0u, 0u },
        { 0u, 0u, 0u, 1u },
        { 1u, 1u, 1u, 1u },
    };
    uint32_t bits = flags | (channels << 4);
    for (uint32_t b = 0u; b < 3u; b++) {
        uint8_t v[4];
        for (uint32_t c = 0u; c < 4u; c++) {
            if ((channels >> c) & 1u) {
                const uint32_t src = (c == 3u && mtlPixelFormat == 1u) ? 0u : c;
                v[c] = bcol[b][src];
            } else {
                v[c] = (c == 3u) ? 1u : 0u;
            }
        }
        for (uint32_t c = 0u; c < 4u; c++) {
            uint8_t one = 0u;
            switch (sw[c]) {
            case 0u: one = 0u; break;
            case 1u: one = 1u; break;
            case 2u: one = v[0]; break;
            case 3u: one = v[1]; break;
            case 4u: one = v[2]; break;
            case 5u: one = v[3]; break;
            default: break;
            }
            if (one) bits |= 1u << (12u + 3u * c + b);
        }
    }
    return bits;
}

static inline uint32_t rdna4x_v4_query_int_channels(const rdna4x_v4_xlib *xl, uint32_t mtlPixelFormat) {
    if (mtlPixelFormat == 0u) return 0u;
    if (xl && xl->int_channels) return xl->int_channels(mtlPixelFormat);
    return rdna4x_v4_int_channels_fallback(mtlPixelFormat);
}

static inline uint32_t rdna4x_v4_query_bicubic_texels(const rdna4x_v4_xlib *xl, uint32_t mtlPixelFormat, uint32_t swzPacked) {
    if (mtlPixelFormat == 0u) return RDNA4X_V4_BICUBIC_TEXELS_UNBOUND;
    const uint32_t w = (xl && xl->bicubic_texels)
        ? xl->bicubic_texels(mtlPixelFormat, swzPacked)
        : rdna4x_v4_bicubic_texels_fallback(mtlPixelFormat, swzPacked);
    return w ? w : RDNA4X_V4_BICUBIC_TEXELS_UNBOUND;
}

/* Compute aligned Set-0 buffer descriptor window and BindOffset residual without 32-bit truncation.
 * Returns 1 on success (*outUseZero = 1 when off == len so caller binds the zero buffer), 0 on invalid/overflow. */
static inline int rdna4x_v4_compute_set0_buf_window(
    uint64_t vkOff, uint64_t bindOff, uint64_t bufLen,
    uint64_t minAlign, uint64_t maxRange,
    uint64_t *outVkOff, uint64_t *outVkRange, uint32_t *outResidual, int *outUseZero)
{
    if (!outVkOff || !outVkRange || !outResidual || !outUseZero) return 0;
    *outVkOff = 0ull; *outVkRange = 0ull; *outResidual = 0u; *outUseZero = 0;
    if (bindOff > bufLen) return 0;
    if (bindOff == bufLen) { *outUseZero = 1; return 1; }
    if (bindOff > UINT64_MAX - vkOff) return 0;
    uint64_t align = minAlign < 16ull ? 16ull : minAlign;
    if ((align & (align - 1ull)) != 0ull) {
        /* Round up to next power of two if a device ever reports non-POT alignment. */
        uint64_t p = 16ull;
        while (p < align && p < (UINT64_C(1) << 30)) p <<= 1;
        align = p;
    }
    const uint64_t absOff = vkOff + bindOff;
    const uint64_t alignedOff = absOff & ~(align - 1ull);
    const uint64_t residual = absOff - alignedOff;
    if (residual > UINT32_MAX) return 0;
    const uint64_t rem = bufLen - bindOff;
    if (residual > UINT64_MAX - rem) return 0;
    uint64_t range = rem + residual;
    if (maxRange > 0ull && range > maxRange) range = maxRange;
    *outVkOff = alignedOff;
    *outVkRange = range;
    *outResidual = (uint32_t)residual;
    return 1;
}

/* Returns 1 when a pipeline's Set-0 descriptor layout fits within VK_KHR_push_descriptor limits. */
static inline int rdna4x_v4_can_use_push_desc(
    int pushDescExt,
    uint32_t maxPushDesc,
    const rdna4x_v4_bind_plan_t *plan)
{
    if (!pushDescExt || maxPushDesc == 0u || !plan || plan->nset0 == 0u) return 0;
    uint32_t total = 0u;
    for (uint32_t i = 0u; i < plan->nset0 && i < RDNA4X_V4_MAX_SET0; i++) {
        const VkDescriptorType ty = (VkDescriptorType)plan->set0[i].vk_type;
        if (ty != VK_DESCRIPTOR_TYPE_SAMPLER &&
            ty != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER &&
            ty != VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE &&
            ty != VK_DESCRIPTOR_TYPE_STORAGE_IMAGE &&
            ty != VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER &&
            ty != VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER &&
            ty != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER &&
            ty != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER &&
            ty != VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT &&
            ty != VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR)
            return 0;
        const uint32_t cnt = plan->set0[i].count ? plan->set0[i].count : 1u;
        if (cnt > maxPushDesc || total > maxPushDesc - cnt) return 0;
        total += cnt;
    }
    return total > 0u && total <= maxPushDesc;
}

/* ---- Stage PushConstant + ArgumentTable spill packer ---- */

typedef struct {
    uint64_t buf_gpu_addr[31];     /* Allocation base BDA (0 if unbound) */
    uint64_t buf_bind_offset[31];  /* Metal bind offset into buffer */
    uint64_t buf_length[31];       /* Full logical MTLBuffer length */
    uint32_t buf_desc_residual[31];/* Residual byte offset for bound Set-0 views */
    uint64_t tex_res_id[128];      /* Set-1 Bindless gpuResourceID (0 if nil) */
    uint32_t tex_levels[128];
    uint32_t tex_level_base[128];
    uint32_t tex_int_channels[128];
    uint32_t tex_bicubic[128];
    uint64_t samp_res_id[16];      /* Set-1 Bindless sampler gpuResourceID */
    uint32_t constexpr_samp_idx[RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS];
    uint32_t vbuf_stride[31];
    uint32_t as_instance_count[31];
    uint64_t rt_sidecar_bda[31];
    uint32_t rt_sidecar_curve_off[31];
    uint32_t rt_sidecar_motion_off[31];
    uint32_t fetched_color[8];
    uint64_t zero_addr;            /* 16-byte aligned immutable zero BDA */
    uint64_t private_arena_addr;   /* 16-byte aligned PrivateArena scratch BDA */
    uint64_t arg_table_addr;       /* 16-byte aligned ArgumentTable spill BDA */
    uint64_t log_buffer_addr;      /* 32-byte aligned MTLLogState ring BDA (0 = off) */
    uint64_t replay_region_addr;   /* 32-byte DispatchRegion record of a folded_groups kernel */
    uint8_t dispatch_region[32];
    uint8_t stage_in_region[32];
    uint32_t viewport_count;
    uint32_t rt_array_len;
    uint32_t stencil_bit;
    uint32_t alpha_ref_bits;
    uint32_t base_vertex;
    uint32_t base_instance;
    uint32_t amp_id;
    uint32_t amp_layer_off;
    uint32_t amp_vp_off;
    uint64_t indirect_range_addr;
    uint32_t indirect_seq;
    uint32_t indirect_base;
    float depth_clamp[2];
    float blend_color[4];
} rdna4x_v4_stage_inputs_t;

/* Whether the stage takes its region from push constants, so a DispatchRegion base reaches it. */
static inline int rdna4x_v4_stage_has_push(const rdna4x_v4_stage_plan_t *sp, uint32_t kind) {
    for (uint32_t i = 0u; sp && i < sp->npush; ++i) {
        if (sp->push[i].kind == kind) return 1;
    }
    return 0;
}

static inline int rdna4x_v4_write_field_bytes(
    uint8_t *pushBuf, size_t pushCap,
    uint8_t *argBuf, size_t argCap,
    uint32_t inArgTable, uint32_t offset, uint32_t size,
    const void *src)
{
    uint8_t *dst = inArgTable ? argBuf : pushBuf;
    const size_t cap = inArgTable ? argCap : pushCap;
    if (!dst || (size_t)offset > cap || (size_t)size > cap - (size_t)offset) return -1;
    memcpy(dst + offset, src, size);
    return 0;
}

/* Pack all push fields (and optional ArgumentTable spill buffer) for one stage.
 * Callers may pack Vertex and Fragment sequentially into the same pushBuf[256]. */
static inline int rdna4x_v4_pack_stage_push(
    const rdna4x_v4_stage_plan_t *sp,
    const rdna4x_v4_stage_inputs_t *in,
    uint8_t *pushBuf, size_t pushCap,
    uint8_t *argBuf, size_t argCap)
{
    if (!sp || !in || !pushBuf || pushCap > RDNA4X_V4_MAX_PUSH_BYTES) return -1;
    if (sp->argument_table_size > 0u) {
        if (!argBuf || argCap < (size_t)sp->argument_table_size || in->arg_table_addr == 0ull)
            return -1;
        memset(argBuf, 0, sp->argument_table_size);
    }
    for (uint32_t i = 0; i < sp->npush; i++) {
        const rdna4x_v4_push_entry_t *f = &sp->push[i];
        uint8_t tmp[32];
        memset(tmp, 0, sizeof tmp);
        if (f->size == 0u || f->size > sizeof tmp) return -1;

        switch (f->kind) {
        case RDNA4X_V4_PF_ARG_TABLE_ADDR:
            if (in->arg_table_addr == 0ull || f->size != 8u) return -1;
            memcpy(tmp, &in->arg_table_addr, 8u);
            break;
        case RDNA4X_V4_PF_SLOT_GUEST_BASE: {
            uint64_t val = 0ull;
            if (f->slot_class == RDNA4X_V4_SLOT_BUFFER) {
                if (f->slot_index < 31u && in->buf_gpu_addr[f->slot_index] != 0ull) {
                    if (in->buf_bind_offset[f->slot_index] > UINT64_MAX - in->buf_gpu_addr[f->slot_index]) return -1;
                    const uint64_t addr = in->buf_gpu_addr[f->slot_index] + in->buf_bind_offset[f->slot_index];
                    if (!rdna4x_v4_slot_guest_base(addr, &val)) return -1;
                } else if (in->zero_addr != 0ull) {
                    if (!rdna4x_v4_slot_guest_base(in->zero_addr, &val)) return -1;
                }
            } else if (f->slot_class == RDNA4X_V4_SLOT_TEXTURE) {
                if (f->slot_index < 128u) val = in->tex_res_id[f->slot_index];
            } else if (f->slot_class == RDNA4X_V4_SLOT_SAMPLER) {
                if (f->slot_index < 16u) val = in->samp_res_id[f->slot_index];
            }
            if (f->size != 8u) return -1;
            memcpy(tmp, &val, 8u);
            break;
        }
        case RDNA4X_V4_PF_SLOT_BOUNDS: {
            uint32_t b[2] = { 0u, 0u };
            if (f->slot_class == RDNA4X_V4_SLOT_BUFFER && f->slot_index < 31u &&
                in->buf_gpu_addr[f->slot_index] != 0ull) {
                const uint64_t off = in->buf_bind_offset[f->slot_index];
                const uint64_t len = in->buf_length[f->slot_index];
                /* Clamp to UINT32_MAX - 1 so TailWord all-ones sentinel is never triggered. */
                const uint64_t cap = (uint64_t)UINT32_MAX - 1ull;
                b[0] = (uint32_t)(off > cap ? cap : off);
                b[1] = (uint32_t)(len > cap ? cap : len);
            }
            if (f->size != 8u) return -1;
            memcpy(tmp, b, 8u);
            break;
        }
        case RDNA4X_V4_PF_SLOT_BIND_OFFSET: {
            uint32_t v = (f->slot_index < 31u) ? in->buf_desc_residual[f->slot_index] : 0u;
            if (f->size != 4u) return -1;
            memcpy(tmp, &v, 4u);
            break;
        }
        case RDNA4X_V4_PF_ZERO_ADDRESS:
            if (in->zero_addr == 0ull || (in->zero_addr & 15ull) != 0ull || f->size != 8u) return -1;
            memcpy(tmp, &in->zero_addr, 8u);
            break;
        case RDNA4X_V4_PF_PRIVATE_ARENA_ADDR:
            if (in->private_arena_addr == 0ull || (in->private_arena_addr & 15ull) != 0ull || f->size != 8u)
                return -1;
            memcpy(tmp, &in->private_arena_addr, 8u);
            break;
        case RDNA4X_V4_PF_DISPATCH_REGION:
            if (f->size != 32u) return -1;
            memcpy(tmp, in->dispatch_region, 32u);
            break;
        case RDNA4X_V4_PF_STAGE_IN_REGION:
            if (f->size != 32u) return -1;
            memcpy(tmp, in->stage_in_region, 32u);
            break;
        case RDNA4X_V4_PF_TEX_LEVELS: {
            uint32_t v = (f->slot_index < 128u) ? in->tex_levels[f->slot_index] : 0u;
            memcpy(tmp, &v, 4u);
            break;
        }
        case RDNA4X_V4_PF_TEX_LEVEL_BASE: {
            uint32_t v = (f->slot_index < 128u) ? in->tex_level_base[f->slot_index] : 0u;
            memcpy(tmp, &v, 4u);
            break;
        }
        case RDNA4X_V4_PF_TEX_INT_CHANNELS: {
            uint32_t v = (f->slot_index < 128u) ? in->tex_int_channels[f->slot_index] : 0u;
            memcpy(tmp, &v, 4u);
            break;
        }
        case RDNA4X_V4_PF_BICUBIC_TEXELS: {
            uint32_t v = (f->slot_index < 128u && in->tex_bicubic[f->slot_index] != 0u)
                ? in->tex_bicubic[f->slot_index]
                : RDNA4X_V4_BICUBIC_TEXELS_UNBOUND;
            memcpy(tmp, &v, 4u);
            break;
        }
        case RDNA4X_V4_PF_CONSTEXPR_SAMPLER: {
            uint32_t v = (f->slot_index < RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS)
                ? in->constexpr_samp_idx[f->slot_index] : 0u;
            memcpy(tmp, &v, 4u);
            break;
        }
        case RDNA4X_V4_PF_VBUF_STRIDE:
        case RDNA4X_V4_PF_STAGE_IN_STRIDE: {
            uint32_t v = (f->slot_index < 31u) ? in->vbuf_stride[f->slot_index] : 0u;
            memcpy(tmp, &v, 4u);
            break;
        }
        case RDNA4X_V4_PF_VIEWPORT_COUNT: {
            uint32_t v = in->viewport_count ? in->viewport_count : 1u;
            memcpy(tmp, &v, 4u);
            break;
        }
        case RDNA4X_V4_PF_RT_ARRAY_LEN: {
            uint32_t v = in->rt_array_len ? in->rt_array_len : 1u;
            memcpy(tmp, &v, 4u);
            break;
        }
        case RDNA4X_V4_PF_STENCIL_BIT:
            memcpy(tmp, &in->stencil_bit, 4u);
            break;
        case RDNA4X_V4_PF_ALPHA_TEST_REF:
            memcpy(tmp, &in->alpha_ref_bits, 4u);
            break;
        case RDNA4X_V4_PF_FETCHED_COLOR: {
            uint32_t v = (f->slot_index < 8u) ? in->fetched_color[f->slot_index] : 0u;
            memcpy(tmp, &v, 4u);
            break;
        }
        case RDNA4X_V4_PF_INSTANCE_COUNT: {
            uint32_t v = (f->slot_index < 31u) ? in->as_instance_count[f->slot_index] : 0u;
            memcpy(tmp, &v, 4u);
            break;
        }
        case RDNA4X_V4_PF_INDIRECT_RANGE:
            memcpy(tmp, &in->indirect_range_addr, 8u);
            break;
        case RDNA4X_V4_PF_INDIRECT_SEQUENCE:
            memcpy(tmp, &in->indirect_seq, 4u);
            break;
        case RDNA4X_V4_PF_INDIRECT_BASE:
            memcpy(tmp, &in->indirect_base, 4u);
            break;
        case RDNA4X_V4_PF_BASE_VTX_INST: {
            uint32_t b[2] = { in->base_vertex, in->base_instance };
            memcpy(tmp, b, 8u);
            break;
        }
        case RDNA4X_V4_PF_AMP_ID:
            memcpy(tmp, &in->amp_id, 4u);
            break;
        case RDNA4X_V4_PF_AMP_LAYER_OFF:
            memcpy(tmp, &in->amp_layer_off, 4u);
            break;
        case RDNA4X_V4_PF_AMP_VP_OFF:
            memcpy(tmp, &in->amp_vp_off, 4u);
            break;
        case RDNA4X_V4_PF_DEPTH_CLAMP_RANGE:
            memcpy(tmp, in->depth_clamp, 8u);
            break;
        case RDNA4X_V4_PF_HALF_BLEND_COLOR:
            memcpy(tmp, in->blend_color, 16u);
            break;
        case RDNA4X_V4_PF_TAIL_WORD: {
            uint32_t z = 0u;
            memcpy(tmp, &z, 4u);
            break;
        }
        case RDNA4X_V4_PF_RT_SIDECAR_ADDR: {
            const uint64_t bda = (f->slot_index < 31u) ? in->rt_sidecar_bda[f->slot_index] : 0ull;
            if (f->size == 16u) {
                uint32_t w[4];
                w[0] = (uint32_t)(bda & 0xffffffffull);
                w[1] = (uint32_t)(bda >> 32);
                w[2] = (f->slot_index < 31u) ? in->rt_sidecar_curve_off[f->slot_index] : 0u;
                w[3] = (f->slot_index < 31u) ? in->rt_sidecar_motion_off[f->slot_index] : 0u;
                memcpy(tmp, w, 16u);
            } else if (f->size == 8u) {
                memcpy(tmp, &bda, 8u);
            } else {
                return -1;
            }
            break;
        }
        case RDNA4X_V4_PF_LOG_BUFFER_ADDR:
            if (f->size != 8u) return -1;
            if (in->log_buffer_addr != 0ull && (in->log_buffer_addr & 31ull) != 0ull) return -1;
            memcpy(tmp, &in->log_buffer_addr, 8u);
            break;
        case RDNA4X_V4_PF_REPLAY_REGION_ADDR:
            if (in->replay_region_addr == 0ull || (in->replay_region_addr & 15ull) != 0ull || f->size != 8u)
                return -1;
            memcpy(tmp, &in->replay_region_addr, 8u);
            break;
        default:
            return -1;
        }
        if (rdna4x_v4_write_field_bytes(pushBuf, pushCap, argBuf, argCap,
                                        f->in_arg_table, f->offset, f->size, tmp) != 0)
            return -1;
    }
    /* Mandatory TailWord zeroing: non-zero tail nulls every other pushed field in shader entry. */
    if (sp->has_tail_word) {
        uint32_t zeroWord = 0u;
        if (rdna4x_v4_write_field_bytes(pushBuf, pushCap, argBuf, argCap,
                                        0u, sp->tail_word, 4u, &zeroWord) != 0)
            return -1;
    }
    return 0;
}

/* ---- Dynamic VkSpecializationInfo builder (supports DeepThreadgroup > 64 + all SpecKeys) ---- */

/* Detect framebuffer fetch ([[color(n)]]) across both legacy Set-0 input attachments and
 * IdentityDomains PushField::FetchedColor (19u). Returns 1 if any color attachment is fetched. */
static inline int rdna4x_v4_plan_detect_fetch(const rdna4x_v4_bind_plan_t *plan,
                                              uint32_t *outMaxColors,
                                              int *outUsesPushedFetch) {
    int hasFetch = 0;
    int usesPushed = 0;
    uint32_t maxColors = outMaxColors ? *outMaxColors : 0u;
    if (plan) {
        for (uint32_t i = 0u; i < plan->nset0; ++i) {
            if (plan->set0[i].source_kind == RDNA4X_V4_SET0_SRC_INPUT ||
                plan->set0[i].vk_type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT) {
                hasFetch = 1;
                if (plan->set0[i].slot_index < 8u && plan->set0[i].slot_index + 1u > maxColors) {
                    maxColors = plan->set0[i].slot_index + 1u;
                }
            }
        }
        const rdna4x_v4_stage_plan_t *spF = rdna4x_v4_find_stage(plan, RDNA4X_V4_STAGE_FRAGMENT);
        if (spF) {
            for (uint32_t i = 0u; i < spF->npush; ++i) {
                if (spF->push[i].kind == RDNA4X_V4_PF_FETCHED_COLOR) {
                    hasFetch = 1;
                    usesPushed = 1;
                    if (spF->push[i].slot_index < 8u && spF->push[i].slot_index + 1u > maxColors) {
                        maxColors = spF->push[i].slot_index + 1u;
                    }
                }
            }
        }
    }
    if (outMaxColors) *outMaxColors = maxColors;
    if (outUsesPushedFetch) *outUsesPushedFetch = usesPushed;
    return hasFetch;
}

/* Pack Metal MTLTextureSwizzleChannels (0..5 per lane) into SpecKey::TextureSwizzle word
 * matching metal2vulkan's TextureSwizzleChannels::word(): r | (g<<3) | (b<<6) | (a<<9). */
static inline uint32_t rdna4x_v4_pack_texture_swizzle_word(uint32_t r, uint32_t g,
                                                           uint32_t b, uint32_t a) {
    return (r & 7u) | ((g & 7u) << 3) | ((b & 7u) << 6) | ((a & 7u) << 9);
}

typedef struct {
    uint32_t local_xyz[3];
    uint32_t deep_threshold; /* 0 -> RDNA4X_V4_DEEP_TG_THRESHOLD (64) */
    int multi_region;
    const uint32_t *tg_lengths;
    size_t tg_length_count;
    uint32_t sample_count;
    uint32_t amp_count;
    uint64_t sparse_tex_mask_lo; /* bits 0..63 for texture slots 0..63 */
    uint64_t sparse_tex_mask_hi; /* bits 0..63 for texture slots 64..127 */
    const uint32_t *tex_swizzles;
    size_t tex_swizzle_count;
    uint64_t tex_swizzle_mask_lo; /* bits 0..63 for explicit swizzles on slots 0..63 */
    uint64_t tex_swizzle_mask_hi; /* bits 0..63 for explicit swizzles on slots 64..127 */
} rdna4x_v4_spec_ctx_t;

static inline int rdna4x_v4_build_vk_spec(
    const rdna4x_v4_stage_plan_t *sp,
    const rdna4x_v4_spec_ctx_t *ctx,
    VkSpecializationMapEntry entries[RDNA4X_V4_MAX_SPEC],
    uint32_t values[RDNA4X_V4_MAX_SPEC],
    VkSpecializationInfo *outInfo)
{
    if (!sp || !ctx || !entries || !values || !outInfo) return -1;
    memset(outInfo, 0, sizeof *outInfo);
    if (sp->nspec == 0u) return 0;
    const uint32_t lx = ctx->local_xyz[0] ? ctx->local_xyz[0] : 1u;
    const uint32_t ly = ctx->local_xyz[1] ? ctx->local_xyz[1] : 1u;
    const uint32_t lz = ctx->local_xyz[2] ? ctx->local_xyz[2] : 1u;
    const uint64_t flat64 = (uint64_t)lx * (uint64_t)ly * (uint64_t)lz;
    if (flat64 == 0ull || flat64 > UINT32_MAX) return -1;
    const uint32_t flat = (uint32_t)flat64;
    const uint32_t thresh = ctx->deep_threshold ? ctx->deep_threshold : RDNA4X_V4_DEEP_TG_THRESHOLD;
    /* DeepThreadgroup tracks Z depth > threshold (matches metal2vulkan lower::dispatch::threadgroup_constants). */
    const uint32_t deep = (lz > thresh) ? 1u : 0u;

    for (uint32_t i = 0; i < sp->nspec; i++) {
        const rdna4x_v4_stage_spec_t *s = &sp->spec[i];
        uint32_t val = s->default_val;
        switch (s->kind) {
        case RDNA4X_V4_SPEC_LOCAL_SIZE_X:      val = lx; break;
        case RDNA4X_V4_SPEC_LOCAL_SIZE_Y:      val = ly; break;
        case RDNA4X_V4_SPEC_LOCAL_SIZE_Z:      val = lz; break;
        case RDNA4X_V4_SPEC_FLAT_LOCAL_SIZE:   val = flat; break;
        case RDNA4X_V4_SPEC_DEEP_THREADGROUP:  val = deep; break;
        case RDNA4X_V4_SPEC_WORKGROUP_SIZE_X:  val = deep ? flat : lx; break;
        case RDNA4X_V4_SPEC_WORKGROUP_SIZE_Y:  val = deep ? 1u : ly; break;
        case RDNA4X_V4_SPEC_WORKGROUP_SIZE_Z:  val = deep ? 1u : lz; break;
        case RDNA4X_V4_SPEC_MULTI_REGION:      val = ctx->multi_region ? 1u : 0u; break;
        case RDNA4X_V4_SPEC_TG_LENGTH:
            val = (ctx->tg_lengths && (size_t)s->index < ctx->tg_length_count)
                ? ctx->tg_lengths[s->index] : s->default_val;
            break;
        case RDNA4X_V4_SPEC_SAMPLE_COUNT:
            val = ctx->sample_count ? ctx->sample_count : s->default_val;
            break;
        case RDNA4X_V4_SPEC_AMP_COUNT:
            val = ctx->amp_count ? ctx->amp_count : s->default_val;
            break;
        case RDNA4X_V4_SPEC_SPARSE_TEXTURE:
            if (s->index < 64u) val = ((ctx->sparse_tex_mask_lo >> s->index) & 1ull) ? 1u : 0u;
            else if (s->index < 128u) val = ((ctx->sparse_tex_mask_hi >> (s->index - 64u)) & 1ull) ? 1u : 0u;
            else val = s->default_val;
            break;
        case RDNA4X_V4_SPEC_TEXTURE_SWIZZLE: {
            int hasExplicit = 0;
            if (s->index < 64u) hasExplicit = ((ctx->tex_swizzle_mask_lo >> s->index) & 1ull) != 0ull;
            else if (s->index < 128u) hasExplicit = ((ctx->tex_swizzle_mask_hi >> (s->index - 64u)) & 1ull) != 0ull;
            val = (hasExplicit && ctx->tex_swizzles && (size_t)s->index < ctx->tex_swizzle_count)
                ? ctx->tex_swizzles[s->index] : s->default_val;
            break;
        }
        default:
            val = s->default_val;
            break;
        }
        values[i] = val;
        entries[i].constantID = s->id;
        entries[i].offset = i * (uint32_t)sizeof(uint32_t);
        entries[i].size = (uint32_t)sizeof(uint32_t);
    }
    outInfo->mapEntryCount = sp->nspec;
    outInfo->pMapEntries = entries;
    outInfo->dataSize = (size_t)sp->nspec * sizeof(uint32_t);
    outInfo->pData = values;
    return 0;
}

/* ---- Set-1 Bindless Heap Descriptor Set Layout & O(1) Slot Allocator ---- */

typedef struct {
    uint32_t sampled_images;
    uint32_t storage_images;
    uint32_t samplers_per_array;
    uint32_t uniform_texel_bufs;
    uint32_t storage_texel_bufs;
    uint32_t tex_slots;       /* 1-slot texture partition [0..tex_slots) */
    uint32_t level_run_base;  /* STORAGE_IMAGES base index for fixed 16-slot multi-mip runs */
    uint32_t level_run_count; /* number of fixed RDNA4X_V4_LEVEL_RUN-slot runs */
} rdna4x_v4_heap_caps_t;

static inline rdna4x_v4_heap_caps_t rdna4x_v4_clamp_heap_caps(
    uint32_t maxSampledUAB,
    uint32_t maxStorageUAB,
    uint32_t maxSamplersUAB,
    uint32_t maxUniformTexelUAB,
    uint32_t maxStorageTexelUAB)
{
    rdna4x_v4_heap_caps_t c;
    c.sampled_images = (maxSampledUAB && maxSampledUAB < 65536u) ? maxSampledUAB : 65536u;
    /* 3 sampler arrays (bindings 2, 3, 4) share maxDescriptorSetUpdateAfterBindSamplers. */
    uint32_t perSamp = 4000u;
    if (maxSamplersUAB && maxSamplersUAB / 3u < perSamp) perSamp = maxSamplersUAB / 3u;
    if (perSamp < 16u) perSamp = 16u;
    c.samplers_per_array = perSamp;
    c.uniform_texel_bufs = (maxUniformTexelUAB && maxUniformTexelUAB < 65536u) ? maxUniformTexelUAB : 65536u;
    c.storage_texel_bufs = (maxStorageTexelUAB && maxStorageTexelUAB < 65536u) ? maxStorageTexelUAB : 65536u;
    uint32_t baseTex = c.sampled_images;
    if (c.uniform_texel_bufs < baseTex) baseTex = c.uniform_texel_bufs;
    if (c.storage_texel_bufs < baseTex) baseTex = c.storage_texel_bufs;
    /* Partition STORAGE_IMAGES into [0..tex_slots) for 1-slot textures + fixed 16-slot runs for multi-mip storage. */
    const uint32_t maxSt = (maxStorageUAB && maxStorageUAB < 131072u) ? maxStorageUAB : 131072u;
    if (maxSt >= baseTex + RDNA4X_V4_LEVEL_RUN) {
        c.tex_slots = baseTex;
        c.level_run_base = c.tex_slots;
        c.level_run_count = (maxSt - c.tex_slots) / RDNA4X_V4_LEVEL_RUN;
    } else {
        c.level_run_count = (maxSt >= 64u) ? (maxSt / 4u) / RDNA4X_V4_LEVEL_RUN : 0u;
        c.tex_slots = maxSt - c.level_run_count * RDNA4X_V4_LEVEL_RUN;
        if (c.tex_slots > baseTex) c.tex_slots = baseTex;
        c.level_run_base = c.tex_slots;
    }
    c.storage_images = c.tex_slots + c.level_run_count * RDNA4X_V4_LEVEL_RUN;
    return c;
}

/* Conservative RADV GFX12 descriptor-pool BO byte estimate for Set-1 bindless heap. */
static inline uint64_t rdna4x_v4_estimate_bindless_pool_bytes(const rdna4x_v4_heap_caps_t *c) {
    if (!c) return 0ull;
    return (uint64_t)c->sampled_images * 64ull +
           (uint64_t)c->storage_images * 64ull +
           (uint64_t)c->samplers_per_array * 3ull * 16ull +
           (uint64_t)c->uniform_texel_bufs * 16ull +
           (uint64_t)c->storage_texel_bufs * 16ull +
           64ull;
}

/* Halve Set-1 bindless descriptor counts cleanly down to a safe floor (256 images/texels,
 * 64 samplers per array) while preserving the tex_slots + 16-slot level_run partition.
 * Returns 1 if any dimension shrank, 0 if already at floor. */
static inline int rdna4x_v4_halve_heap_caps(rdna4x_v4_heap_caps_t c,
                                            rdna4x_v4_heap_caps_t *out) {
    if (!out) return 0;
    const uint32_t kMinImg = 256u;
    const uint32_t kMinSmp = 64u;
    uint32_t nSampled = (c.sampled_images > kMinImg) ? (c.sampled_images / 2u) : c.sampled_images;
    if (c.sampled_images > kMinImg && nSampled < kMinImg) nSampled = kMinImg;
    uint32_t nStorage = (c.storage_images > kMinImg) ? (c.storage_images / 2u) : c.storage_images;
    if (c.storage_images > kMinImg && nStorage < kMinImg) nStorage = kMinImg;
    uint32_t nUTexel = (c.uniform_texel_bufs > kMinImg) ? (c.uniform_texel_bufs / 2u) : c.uniform_texel_bufs;
    if (c.uniform_texel_bufs > kMinImg && nUTexel < kMinImg) nUTexel = kMinImg;
    uint32_t nSTexel = (c.storage_texel_bufs > kMinImg) ? (c.storage_texel_bufs / 2u) : c.storage_texel_bufs;
    if (c.storage_texel_bufs > kMinImg && nSTexel < kMinImg) nSTexel = kMinImg;
    uint32_t nSmp = (c.samplers_per_array > kMinSmp) ? (c.samplers_per_array / 2u) : c.samplers_per_array;
    if (c.samplers_per_array > kMinSmp && nSmp < kMinSmp) nSmp = kMinSmp;

    rdna4x_v4_heap_caps_t next = rdna4x_v4_clamp_heap_caps(
        nSampled, nStorage, nSmp * 3u, nUTexel, nSTexel);
    *out = next;
    return (next.sampled_images < c.sampled_images ||
            next.storage_images < c.storage_images ||
            next.samplers_per_array < c.samplers_per_array ||
            next.uniform_texel_bufs < c.uniform_texel_bufs ||
            next.storage_texel_bufs < c.storage_texel_bufs) ? 1 : 0;
}

/* Scale Set-1 bindless descriptor heap caps to fit within a Small-BAR host's CPU-visible
 * VRAM budget so many concurrent non-WindowServer apps coexist without exhausting the
 * kernel's aggregate visible-VRAM cap. WindowServer and Full-BAR hosts (>= 1 GiB
 * host-visible VRAM) retain full caps untouched. */
static inline rdna4x_v4_heap_caps_t rdna4x_v4_scale_heap_caps_for_budget(
    rdna4x_v4_heap_caps_t base,
    uint64_t host_vis_vram_bytes,
    int is_ws)
{
    if (is_ws || host_vis_vram_bytes == 0ull || host_vis_vram_bytes >= (1ull << 30)) {
        return base;
    }
    const uint64_t target = host_vis_vram_bytes / 256ull;
    rdna4x_v4_heap_caps_t cur = base;
    while (rdna4x_v4_estimate_bindless_pool_bytes(&cur) > target) {
        rdna4x_v4_heap_caps_t next;
        if (!rdna4x_v4_halve_heap_caps(cur, &next)) break;
        cur = next;
    }
    return cur;
}

static inline void rdna4x_v4_heap_layout_bindings(
    const rdna4x_v4_heap_caps_t *caps,
    VkDescriptorSetLayoutBinding outBindings[RDNA4X_V4_HEAP_BINDING_COUNT],
    VkDescriptorBindingFlags outFlags[RDNA4X_V4_HEAP_BINDING_COUNT])
{
    const VkDescriptorType types[RDNA4X_V4_HEAP_BINDING_COUNT] = {
        VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        VK_DESCRIPTOR_TYPE_SAMPLER,
        VK_DESCRIPTOR_TYPE_SAMPLER,
        VK_DESCRIPTOR_TYPE_SAMPLER,
        VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER,
        VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,
    };
    const uint32_t counts[RDNA4X_V4_HEAP_BINDING_COUNT] = {
        caps->sampled_images,
        caps->storage_images,
        caps->samplers_per_array,
        caps->samplers_per_array,
        caps->samplers_per_array,
        caps->uniform_texel_bufs,
        caps->storage_texel_bufs,
    };
    const VkDescriptorBindingFlags fl =
        VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
        VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT |
        VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;
    for (uint32_t i = 0; i < RDNA4X_V4_HEAP_BINDING_COUNT; i++) {
        memset(&outBindings[i], 0, sizeof outBindings[i]);
        outBindings[i].binding = i;
        outBindings[i].descriptorType = types[i];
        outBindings[i].descriptorCount = counts[i];
        outBindings[i].stageFlags = VK_SHADER_STAGE_ALL;
        outFlags[i] = fl;
    }
}

/* Simple O(1) index allocator for Set-1 Bindless slots (index 0 is always reserved for null/default). */
typedef struct {
    uint32_t next;
    uint32_t limit;
    uint32_t *free_list;
    uint32_t free_count;
    uint32_t free_cap;
} rdna4x_v4_slot_alloc_t;

static inline int rdna4x_v4_slot_alloc_init(rdna4x_v4_slot_alloc_t *a, uint32_t limit) {
    if (!a || limit < 2u) return -1;
    memset(a, 0, sizeof *a);
    a->next = 1u;
    a->limit = limit;
    return 0;
}

static inline void rdna4x_v4_slot_alloc_destroy(rdna4x_v4_slot_alloc_t *a) {
    if (!a) return;
    free(a->free_list);
    memset(a, 0, sizeof *a);
}

static inline uint32_t rdna4x_v4_slot_alloc_take(rdna4x_v4_slot_alloc_t *a) {
    if (!a) return 0u;
    if (a->free_count > 0u) return a->free_list[--a->free_count];
    if (a->next < a->limit) return a->next++;
    return 0u;
}

static inline void rdna4x_v4_slot_alloc_give(rdna4x_v4_slot_alloc_t *a, uint32_t idx) {
    if (!a || idx == 0u || idx >= a->limit) return;
    if (a->free_count == a->free_cap) {
        uint32_t ncap = a->free_cap ? a->free_cap * 2u : 64u;
        if (ncap > a->limit) ncap = a->limit;
        if (ncap <= a->free_cap) return;
        uint32_t *nf = (uint32_t *)realloc(a->free_list, (size_t)ncap * sizeof(uint32_t));
        if (!nf) return;
        a->free_list = nf;
        a->free_cap = ncap;
    }
    a->free_list[a->free_count++] = idx;
}

static inline void rdna4x_v4_slot_alloc_clamp_limit(rdna4x_v4_slot_alloc_t *a, uint32_t max_limit) {
    if (!a || max_limit < 2u || max_limit >= a->limit) return;
    uint32_t eff = max_limit;
    if (eff < a->next) eff = a->next;
    if (eff >= a->limit) return;
    a->limit = eff;
    uint32_t keep = 0u;
    for (uint32_t i = 0u; i < a->free_count; ++i) {
        if (a->free_list[i] < eff) a->free_list[keep++] = a->free_list[i];
    }
    a->free_count = keep;
}

/* Fence-gated FIFO retirement queue for Set-1 Bindless slots, multi-mip level runs, and deferred Vulkan handles. */
#define RDNA4X_V4_RETIRE_TEX_SLOT    1u
#define RDNA4X_V4_RETIRE_LEVEL_RUN   2u
#define RDNA4X_V4_RETIRE_SMP_SLOT    3u
#define RDNA4X_V4_RETIRE_CSMP_SLOT   4u
#define RDNA4X_V4_RETIRE_IMAGE_VIEW  5u
#define RDNA4X_V4_RETIRE_BUFFER_VIEW 6u
#define RDNA4X_V4_RETIRE_IMAGE       7u
#define RDNA4X_V4_RETIRE_MEMORY      8u

typedef struct {
    uint64_t stamp;
    uint32_t kind;
    uint32_t index;
    uint64_t handles[4];
} rdna4x_v4_retire_entry_t;

typedef struct {
    rdna4x_v4_retire_entry_t *items;
    size_t head, count, cap;
} rdna4x_v4_retire_ring_t;

static inline void rdna4x_v4_retire_destroy(rdna4x_v4_retire_ring_t *r) {
    if (!r) return;
    free(r->items);
    memset(r, 0, sizeof *r);
}

static inline int rdna4x_v4_retire_push(rdna4x_v4_retire_ring_t *r, rdna4x_v4_retire_entry_t e) {
    if (!r) return 0;
    if (r->head > 0u && r->count == r->cap) {
        const size_t live = r->count - r->head;
        memmove(r->items, r->items + r->head, live * sizeof *r->items);
        r->count = live;
        r->head = 0u;
    }
    if (r->count == r->cap) {
        const size_t ncap = r->cap ? r->cap * 2u : 64u;
        if (ncap > SIZE_MAX / sizeof *r->items) return 0;
        rdna4x_v4_retire_entry_t *ni = (rdna4x_v4_retire_entry_t *)realloc(r->items, ncap * sizeof *ni);
        if (!ni) return 0;
        r->items = ni;
        r->cap = ncap;
    }
    r->items[r->count++] = e;
    return 1;
}

static inline int rdna4x_v4_retire_pop(rdna4x_v4_retire_ring_t *r, uint64_t completed, rdna4x_v4_retire_entry_t *out) {
    if (!r || !out || r->head >= r->count || r->items[r->head].stamp > completed) return 0;
    *out = r->items[r->head++];
    if (r->head == r->count) r->head = r->count = 0u;
    return 1;
}

static inline size_t rdna4x_v4_retire_pending(const rdna4x_v4_retire_ring_t *r) {
    return r ? (r->count - r->head) : 0u;
}

static inline VkSamplerCreateInfo rdna4x_v4_constexpr_sampler_ci(
    const rdna4x_v4_constexpr_sampler_t *cs,
    VkSamplerReductionModeCreateInfo *outRed)
{
    VkSamplerCreateInfo ci;
    memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    ci.magFilter = (VkFilter)cs->mag_filter;
    ci.minFilter = (VkFilter)cs->min_filter;
    ci.mipmapMode = (VkSamplerMipmapMode)cs->mipmap_mode;
    ci.addressModeU = (VkSamplerAddressMode)cs->addr_u;
    ci.addressModeV = (VkSamplerAddressMode)cs->addr_v;
    ci.addressModeW = (VkSamplerAddressMode)cs->addr_w;
    ci.mipLodBias = cs->mip_lod_bias;
    ci.anisotropyEnable = cs->max_anisotropy > 1.0f ? VK_TRUE : VK_FALSE;
    ci.maxAnisotropy = cs->max_anisotropy > 1.0f ? cs->max_anisotropy : 1.0f;
    ci.compareEnable = cs->compare_enable ? VK_TRUE : VK_FALSE;
    ci.compareOp = (VkCompareOp)cs->compare_op;
    ci.minLod = cs->min_lod;
    ci.maxLod = cs->max_lod;
    ci.borderColor = (VkBorderColor)cs->border_color;
    if (outRed && cs->reduction_mode != 0u) {
        memset(outRed, 0, sizeof *outRed);
        outRed->sType = VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO;
        outRed->reductionMode = (VkSamplerReductionMode)cs->reduction_mode;
        ci.pNext = outRed;
    }
    return ci;
}

/* ---- RADV Rev 1 RT-MLAS pipeline create flags2 & Subgroup Size Control helpers ---- */

typedef struct {
    VkStructureType sType;
    const void *pNext;
    uint64_t flags;
} rdna4x_v4_pipeline_flags2_t;

static inline const void *rdna4x_v4_fill_mlas_create_flags2(
    rdna4x_v4_pipeline_flags2_t *out, const void *next, int allowMlas)
{
    if (!out || !allowMlas) return next;
    out->sType = (VkStructureType)RDNA4X_VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO;
    out->pNext = next;
    out->flags = RDNA4X_VK_PIPELINE_CREATE_2_RT_ALLOW_MLAS_AMDX;
    return out;
}

/* Compute VUID-compliant VkPipelineShaderStageCreateInfo subgroup size control settings:
 *  - VUID-02755: ALLOW_VARYING_SUBGROUP_SIZE_BIT is never combined with requiredSubgroupSize.
 *  - VUID-02756: requiredSubgroupSize is only chained when subgroupSizeControl is enabled and
 *                minSg <= reqSg <= maxSg.
 *  - VUID-02758: REQUIRE_FULL_SUBGROUPS_BIT is only set when computeFullSubgroups is enabled and
 *                local[0] is a non-zero multiple of requiredSubgroupSize. */
static inline void rdna4x_v4_compute_subgroup_config(
    uint32_t reqSg,
    int reqFull,
    int allowVarying,
    int hasSgControl,
    int hasFullSg,
    uint32_t minSg,
    uint32_t maxSg,
    const uint32_t local[3],
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo *outSgCi,
    VkPipelineShaderStageCreateFlags *outFlags,
    int *outChainSg)
{
    if (outSgCi) memset(outSgCi, 0, sizeof *outSgCi);
    if (outFlags) *outFlags = 0u;
    if (outChainSg) *outChainSg = 0;
    if (!hasSgControl) return;
    if (reqSg != 0u && minSg != 0u && reqSg >= minSg && reqSg <= maxSg) {
        if (outSgCi) {
            outSgCi->sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO;
            outSgCi->pNext = NULL;
            outSgCi->requiredSubgroupSize = reqSg;
        }
        if (outChainSg) *outChainSg = 1;
        if (reqFull && hasFullSg && local && local[0] > 0u && (local[0] % reqSg) == 0u) {
            if (outFlags) *outFlags |= VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT;
        }
    } else if (allowVarying) {
        if (outFlags) *outFlags |= VK_PIPELINE_SHADER_STAGE_CREATE_ALLOW_VARYING_SUBGROUP_SIZE_BIT;
    }
}



#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RDNA4X_V5_ABI_VERSION              5u
#define RDNA4X_V5_MAX_COLORS               8u
#define RDNA4X_V5_MAX_FACT_SLOTS           64u
#define RDNA4X_V5_MAX_VARIANT_JSON         4096u
#define RDNA4X_V5_COLOR_WRITE_MASK_ALL     0xFu
#define RDNA4X_V5_NO_EXPLICIT_VIS_GROUP    0xFFFFFFFFu

/* Compile option bit extending RDNA4X_V4_OPT_* (bits 0..9 stay identical). */
#define RDNA4X_V5_OPT_TRY_MATMUL2D         (1u << 10)

/* RuntimeFact bitmask indices (mirrors crates/metal2vulkan/src/pipeline/facts.rs). */
#define RDNA4X_V5_FACT_SRGB_TEXTURE               (UINT64_C(1) << 0)
#define RDNA4X_V5_FACT_SRGB_STORAGE               (UINT64_C(1) << 1)
#define RDNA4X_V5_FACT_STORAGE_TEX_FORMAT         (UINT64_C(1) << 2)
#define RDNA4X_V5_FACT_CONSTEXPR_SAMPLED          (UINT64_C(1) << 3)
#define RDNA4X_V5_FACT_CUBIC_SAMPLER              (UINT64_C(1) << 4)
#define RDNA4X_V5_FACT_ANISOTROPIC_SAMPLER        (UINT64_C(1) << 5)
#define RDNA4X_V5_FACT_TEXEL_BUFFER_PARTS         (UINT64_C(1) << 6)
#define RDNA4X_V5_FACT_TEXTURE_SWIZZLE            (UINT64_C(1) << 7)
#define RDNA4X_V5_FACT_CROSS_CLASS_READS          (UINT64_C(1) << 8)
#define RDNA4X_V5_FACT_OPENCL_LINE_TEXTURE        (UINT64_C(1) << 9)
#define RDNA4X_V5_FACT_SIMDGROUP_EMULATION        (UINT64_C(1) << 10)
#define RDNA4X_V5_FACT_FUNCTION_TABLE_RANGE       (UINT64_C(1) << 11)
#define RDNA4X_V5_FACT_DEPTH_CLAMP_RANGE          (UINT64_C(1) << 12)
#define RDNA4X_V5_FACT_ROTATED_WEIGHTS            (UINT64_C(1) << 13)
#define RDNA4X_V5_FACT_AMPLIFICATION_DRAWS        (UINT64_C(1) << 14)
#define RDNA4X_V5_FACT_PARTIAL_THREADGROUPS       (UINT64_C(1) << 15)
#define RDNA4X_V5_FACT_GRID_TILES                 (UINT64_C(1) << 16)
#define RDNA4X_V5_FACT_FLAT_GRID                  (UINT64_C(1) << 17)
#define RDNA4X_V5_FACT_FOLDED_GROUPS              (UINT64_C(1) << 18)
#define RDNA4X_V5_FACT_REPLAY_BINDINGS            (UINT64_C(1) << 19)
#define RDNA4X_V5_FACT_STENCIL_BIT_DRAWS          (UINT64_C(1) << 20)
#define RDNA4X_V5_FACT_ROBUST_STORAGE_BUFFERS     (UINT64_C(1) << 21)
#define RDNA4X_V5_FACT_TILE_FUNCTION              (UINT64_C(1) << 22)
#define RDNA4X_V5_FACT_IMAGEBLOCK_EXPLICIT        (UINT64_C(1) << 23)
#define RDNA4X_V5_FACT_ZEROED_DROPPED_COLORS      (UINT64_C(1) << 24)
#define RDNA4X_V5_FACT_QUAD_PRIMITIVE_IDS         (UINT64_C(1) << 25)
#define RDNA4X_V5_FACT_PRIVATE_LIST               (UINT64_C(1) << 26)
#define RDNA4X_V5_FACT_REGION_VIEWPORTS           (UINT64_C(1) << 27)
#define RDNA4X_V5_FACT_ALL_MASK                   ((UINT64_C(1) << 28) - 1ull)

/* Cross-class SampledType ids for VariantKey JSON ("Float" / "Uint" / "Sint" / "Uint64"). */
#define RDNA4X_V5_SAMPLED_FLOAT  0u
#define RDNA4X_V5_SAMPLED_UINT   1u
#define RDNA4X_V5_SAMPLED_SINT   2u
#define RDNA4X_V5_SAMPLED_UINT64 3u

/* SamplerWord bitmasks matching crates/metal2vulkan/src/metal/sampler.rs. */
#define RDNA4X_V5_SAMPLER_WORD_ANISOTROPIC (1u << 21)
#define RDNA4X_V5_SAMPLER_WORD_CUBIC       (1u << 30)
#define RDNA4X_V5_SAMPLER_WORD_CUBIC_STATE \
    ((1u << 0) | (3u << 3) | (0x1FFu << 5) | (3u << 14) | (3u << 19) | (1u << 21))

/* Apple extended-range format kinds for VariantKey JSON. */
#define RDNA4X_V5_EXRANGE_NONE    0u
#define RDNA4X_V5_EXRANGE_BGR10   1u
#define RDNA4X_V5_EXRANGE_BGRA10  2u
#define RDNA4X_V5_EXRANGE_PLANES  3u

/* Wire-ABI C structs (must match crates/garnet-m2vrt byte-for-byte). */

typedef struct {
    uint32_t struct_size;
    uint32_t version;
    uint32_t api_version;
    uint32_t max_push_constants_size;
    uint32_t subgroup_size;
    uint32_t min_subgroup_size;
    uint32_t max_subgroup_size;
    uint32_t max_compute_shared_memory_size;
    uint32_t max_compute_workgroup_invocations;
    uint32_t max_compute_workgroup_size_x;
    uint32_t max_compute_workgroup_size_y;
    uint32_t max_compute_workgroup_size_z;
    uint32_t min_storage_buffer_offset_alignment;
    uint32_t max_storage_buffer_range;
    uint64_t feature_flags_lo;
    uint64_t feature_flags_hi;
    uint32_t vk_property_flags;
    uint32_t reserved;
} rdna4x_v5_device_profile_t;

typedef struct {
    uint32_t pixel_format;
    uint32_t blending_enabled;
    uint32_t src_rgb;
    uint32_t dst_rgb;
    uint32_t rgb_op;
    uint32_t src_alpha;
    uint32_t dst_alpha;
    uint32_t alpha_op;
    uint32_t write_mask;
} rdna4x_v5_color_attachment_t;

typedef struct {
    uint32_t partition_mode;
    uint32_t output_winding_order;
    uint32_t control_point_index_type;
    uint32_t step_function;
    uint32_t max_tessellation_factor;
    uint32_t factor_scale_enabled;
    uint32_t tessellation_factor_format;
    uint32_t reserved;
} rdna4x_v5_tessellation_desc_t;

typedef struct {
    uint32_t struct_size;
    uint32_t reserved;
    uint64_t sample_mask;
    uint64_t alpha_test_function;
    uint64_t logic_operation;
    uint64_t vertex_amplification_mode;
    uint32_t sample_coverage_bits;
    uint32_t sample_coverage_invert;
    uint32_t alpha_test_enabled;
    uint32_t logic_operation_enabled;
    uint32_t clip_distance_enable_mask;
    uint32_t point_smooth_enabled;
    uint32_t point_coord_lower_left;
    uint32_t point_size_output_vs;
    uint32_t two_side_enabled;
    uint32_t vertex_depth_compare_clamp_mask;
    uint32_t fragment_depth_compare_clamp_mask;
    uint32_t depth_stencil_write_disabled;
    uint32_t needs_custom_border_color_samplers;
    uint32_t explicit_visibility_group_id;
    uint32_t open_gl_mode_enabled;
    uint32_t padding;
} rdna4x_v5_private_render_state_t;

typedef struct {
    const rdna4x_v4_module_t *module;
    const uint8_t *air;
    size_t air_len;
    const uint8_t *entry_name;
    size_t entry_name_len;
    const rdna4x_v4_linked_handle_t *linked;
    size_t nlinked;
} rdna4x_v5_stage_spec_t;

typedef struct {
    uint32_t struct_size;
    uint32_t version;
    uint32_t flags;
    uint32_t timeout_ms;
    rdna4x_v5_stage_spec_t kernel;
    const rdna4x_v4_vertex_descriptor_t *stage_input;
    uint32_t max_total_threads_per_threadgroup;
    uint32_t tg_size_is_multiple_of_exec_width;
    uint32_t support_icb;
    uint32_t max_call_stack_depth;
    uint32_t open_cl_mode;
    uint32_t reserved;
} rdna4x_v5_compute_desc_t;

typedef struct {
    uint32_t struct_size;
    uint32_t version;
    uint32_t flags;
    uint32_t timeout_ms;
    rdna4x_v5_stage_spec_t tile;
    uint32_t color_formats[8];
    uint32_t raster_sample_count;
    uint32_t threadgroup_size_matches_tile_size;
    uint32_t max_total_threads_per_threadgroup;
    uint32_t max_call_stack_depth;
} rdna4x_v5_tile_desc_t;

typedef struct {
    uint32_t struct_size;
    uint32_t version;
    uint32_t flags;
    uint32_t timeout_ms;
    rdna4x_v5_stage_spec_t vertex;
    rdna4x_v5_stage_spec_t fragment;
    rdna4x_v5_color_attachment_t color_attachments[8];
    uint32_t depth_format;
    uint32_t stencil_format;
    uint32_t raster_sample_count;
    uint32_t alpha_to_coverage;
    uint32_t alpha_to_one;
    uint32_t rasterization_enabled;
    uint32_t input_primitive_topology;
    uint32_t max_vertex_amplification_count;
    uint32_t support_icb;
    uint32_t max_vertex_call_stack_depth;
    uint32_t max_fragment_call_stack_depth;
    uint32_t texture_write_rounding_mode;
    uint32_t reserved;
    const rdna4x_v4_vertex_descriptor_t *vertex_descriptor;
    const rdna4x_v5_tessellation_desc_t *tessellation;
    const rdna4x_v5_private_render_state_t *private_state;
} rdna4x_v5_render_desc_t;

typedef struct {
    uint32_t struct_size;
    uint32_t version;
    uint32_t flags;
    uint32_t timeout_ms;
    rdna4x_v5_stage_spec_t object;
    rdna4x_v5_stage_spec_t mesh;
    rdna4x_v5_stage_spec_t fragment;
    rdna4x_v5_color_attachment_t color_attachments[8];
    uint32_t depth_format;
    uint32_t stencil_format;
    uint32_t raster_sample_count;
    uint32_t rasterization_enabled;
    uint32_t alpha_to_coverage;
    uint32_t alpha_to_one;
    uint32_t support_icb;
    uint32_t texture_write_rounding_mode;
    uint32_t max_total_threads_per_object_tg;
    uint32_t max_total_threads_per_mesh_tg;
    uint32_t max_total_threadgroups_per_mesh_grid;
    uint32_t obj_tg_multiple_of_exec_width;
    uint32_t mesh_tg_multiple_of_exec_width;
    uint32_t payload_memory_length;
    uint32_t max_vertex_amplification_count;
    uint32_t reserved;
} rdna4x_v5_mesh_desc_t;

/* Optional ABI v5 dispatch table resolved via dlsym alongside rdna4x_v4_xlib. */
typedef struct {
    int available;
    uint32_t (*v5_abi_version)(void);
    int (*profile_fingerprint)(const rdna4x_v5_device_profile_t *profile,
                               uint8_t *out_sha256, char *err, size_t err_len);
    int (*compile_compute)(const rdna4x_v5_compute_desc_t *desc,
                           const rdna4x_v5_device_profile_t *profile,
                           const uint8_t *variant_json, size_t variant_json_len,
                           uint8_t **out_spv, size_t *out_spv_len,
                           uint8_t **out_meta, size_t *out_meta_len,
                           char *err, size_t err_len);
    int (*compile_tile)(const rdna4x_v5_tile_desc_t *desc,
                        const rdna4x_v5_device_profile_t *profile,
                        const uint8_t *variant_json, size_t variant_json_len,
                        uint8_t **out_spv, size_t *out_spv_len,
                        uint8_t **out_meta, size_t *out_meta_len,
                        char *err, size_t err_len);
    int (*compile_render)(const rdna4x_v5_render_desc_t *desc,
                          const rdna4x_v5_device_profile_t *profile,
                          const uint8_t *variant_json, size_t variant_json_len,
                          uint8_t **out_vert_spv, size_t *out_vert_spv_len,
                          uint8_t **out_frag_spv, size_t *out_frag_spv_len,
                          uint8_t **out_meta, size_t *out_meta_len,
                          char *err, size_t err_len);
    int (*compile_mesh)(const rdna4x_v5_mesh_desc_t *desc,
                        const rdna4x_v5_device_profile_t *profile,
                        const uint8_t *variant_json, size_t variant_json_len,
                        uint8_t **out_obj_spv, size_t *out_obj_spv_len,
                        uint8_t **out_mesh_spv, size_t *out_mesh_spv_len,
                        uint8_t **out_frag_spv, size_t *out_frag_spv_len,
                        uint8_t **out_meta, size_t *out_meta_len,
                        char *err, size_t err_len);
    int (*variant_digest)(const uint8_t *variant_json, size_t variant_json_len,
                          uint8_t *out_sha256, char *err, size_t err_len);
} rdna4x_v5_xlib;

/* Load pipeline-variant compiler symbols from an already-opened libgarnet_m2vrt handle
 * (GM2VRT_ABI_VERSION == 2). Returns 1 if available, 0 otherwise. */
static inline int rdna4x_v5_xlib_load(rdna4x_v5_xlib *x5, const rdna4x_v4_xlib *x4) {
    if (!x5) return 0;
    memset(x5, 0, sizeof(*x5));
    if (!x4 || !x4->dl) return 0;
    *(void **)&x5->v5_abi_version = dlsym(x4->dl, "gm2vrt_abi_version");
    if (!x5->v5_abi_version || x5->v5_abi_version() != GM2VRT_ABI_VERSION) {
        memset(x5, 0, sizeof(*x5));
        return 0;
    }
    *(void **)&x5->profile_fingerprint = dlsym(x4->dl, "gm2vrt_pipeline_profile_fingerprint");
    *(void **)&x5->compile_compute     = dlsym(x4->dl, "gm2vrt_pipeline_compile_compute");
    *(void **)&x5->compile_tile        = dlsym(x4->dl, "gm2vrt_pipeline_compile_tile");
    *(void **)&x5->compile_render      = dlsym(x4->dl, "gm2vrt_pipeline_compile_render");
    *(void **)&x5->compile_mesh        = dlsym(x4->dl, "gm2vrt_pipeline_compile_mesh");
    *(void **)&x5->variant_digest      = dlsym(x4->dl, "gm2vrt_pipeline_variant_digest");
    if (!x5->profile_fingerprint || !x5->compile_compute || !x5->compile_tile ||
        !x5->compile_render || !x5->compile_mesh || !x5->variant_digest) {
        memset(x5, 0, sizeof(*x5));
        return 0;
    }
    x5->available = 1;
    return 1;
}

/* ---- Pure C helpers: defaults, RuntimeFacts parser, VariantKey JSON builder ---- */

static inline int rdna4x_v5_variants_enabled(const char *envVal) {
    return !(envVal && envVal[0] == '0' && envVal[1] == '\0');
}

static inline void rdna4x_v5_profile_from_v4(rdna4x_v5_device_profile_t *out,
                                             const rdna4x_v4_device_profile_t *v4,
                                             uint64_t feature_flags_hi) {
    if (!out || !v4) return;
    memset(out, 0, sizeof(*out));
    out->struct_size                         = (uint32_t)sizeof(*out);
    out->version                             = RDNA4X_V5_ABI_VERSION;
    out->api_version                         = v4->api_version;
    out->max_push_constants_size             = v4->max_push_constants_size;
    out->subgroup_size                       = v4->subgroup_size;
    out->min_subgroup_size                   = v4->min_subgroup_size;
    out->max_subgroup_size                   = v4->max_subgroup_size;
    out->max_compute_shared_memory_size      = v4->max_compute_shared_memory_size;
    out->max_compute_workgroup_invocations   = v4->max_compute_workgroup_invocations;
    out->max_compute_workgroup_size_x        = v4->max_compute_workgroup_size_x;
    out->max_compute_workgroup_size_y        = v4->max_compute_workgroup_size_y;
    out->max_compute_workgroup_size_z        = v4->max_compute_workgroup_size_z;
    out->min_storage_buffer_offset_alignment = v4->min_storage_buffer_offset_alignment;
    out->max_storage_buffer_range            = v4->max_storage_buffer_range;
    out->feature_flags_lo                    = v4->feature_flags;
    out->feature_flags_hi                    = feature_flags_hi;
    out->vk_property_flags                   = 0u;
    out->reserved                            = 0u;
}

static inline void rdna4x_v5_private_render_state_init(rdna4x_v5_private_render_state_t *s) {
    if (!s) return;
    memset(s, 0, sizeof(*s));
    s->struct_size                  = (uint32_t)sizeof(*s);
    s->sample_mask                  = UINT64_MAX;
    s->sample_coverage_bits         = 0x3F800000u; /* 1.0f */
    s->clip_distance_enable_mask    = 0xFFu;
    s->explicit_visibility_group_id = RDNA4X_V5_NO_EXPLICIT_VIS_GROUP;
}

static inline void rdna4x_v5_color_attachment_init(rdna4x_v5_color_attachment_t *ca,
                                                   uint32_t pixel_format) {
    if (!ca) return;
    memset(ca, 0, sizeof(*ca));
    ca->pixel_format = pixel_format;
    ca->src_rgb      = 1u; /* MTLBlendFactorOne */
    ca->dst_rgb      = 0u; /* MTLBlendFactorZero */
    ca->rgb_op       = 0u; /* MTLBlendOperationAdd */
    ca->src_alpha    = 1u;
    ca->dst_alpha    = 0u;
    ca->alpha_op     = 0u;
    ca->write_mask   = pixel_format ? RDNA4X_V5_COLOR_WRITE_MASK_ALL : 0u;
}

typedef struct {
    uint32_t fact_bit;   /* 0..27 matching RDNA4X_V5_FACT_* bit index */
    uint32_t stage;      /* RDNA4X_V4_STAGE_* */
    uint32_t slot_class; /* RDNA4X_V4_SLOT_* */
    uint32_t slot_index;
    uint32_t flags;      /* Optional fact detail (e.g. ConstexprSampled address modes packed) */
} rdna4x_v5_fact_slot_t;

typedef struct {
    uint64_t mask;
    uint32_t color_write_mask;   /* 8-bit bitmask of color outputs declared by FS */
    uint32_t tile_imageblock_bytes;
    uint32_t tile_sized;
    uint32_t writes_depth;
    uint32_t reads_barycentric;
    uint32_t payload_bytes;
    uint32_t nslots;
    rdna4x_v5_fact_slot_t slots[RDNA4X_V5_MAX_FACT_SLOTS];
} rdna4x_v5_runtime_facts_t;

static inline int rdna4x_v5_parse_fact_slot_obj(rdna4x_v4_jcur_t *c, rdna4x_v5_fact_slot_t *out) {
    memset(out, 0, sizeof(*out));
    if (!rdna4x_v4_jch(c, '{')) return 0;
    if (rdna4x_v4_jch(c, '}')) return 1;
    char k[32];
    for (;;) {
        if (!rdna4x_v4_jstr(c, k, sizeof k) || !rdna4x_v4_jch(c, ':')) return 0;
        if (strcmp(k, "fact") == 0) { if (!rdna4x_v4_ju32(c, &out->fact_bit)) return 0; }
        else if (strcmp(k, "stage") == 0) { if (!rdna4x_v4_ju32(c, &out->stage)) return 0; }
        else if (strcmp(k, "class") == 0) { if (!rdna4x_v4_ju32(c, &out->slot_class)) return 0; }
        else if (strcmp(k, "index") == 0) { if (!rdna4x_v4_ju32(c, &out->slot_index)) return 0; }
        else if (strcmp(k, "flags") == 0) { if (!rdna4x_v4_ju32(c, &out->flags)) return 0; }
        else if (!rdna4x_v4_jskip(c, 0)) return 0;
        if (rdna4x_v4_jch(c, ',')) continue;
        return rdna4x_v4_jch(c, '}');
    }
}

static inline int rdna4x_v5_ju64(rdna4x_v4_jcur_t *c, uint64_t *out) {
    rdna4x_v4_jws(c);
    if (c->p >= c->end || !isdigit((unsigned char)*c->p)) return 0;
    uint64_t v = 0;
    while (c->p < c->end && isdigit((unsigned char)*c->p)) {
        uint64_t d = (uint64_t)(*c->p - '0');
        if (v > (UINT64_MAX - d) / 10ull) return 0;
        v = v * 10ull + d;
        c->p++;
    }
    if (out) *out = v;
    return 1;
}

static inline int rdna4x_v5_parse_runtime_facts_obj(rdna4x_v4_jcur_t *c,
                                                    rdna4x_v5_runtime_facts_t *out) {
    if (!rdna4x_v4_jch(c, '{')) return 0;
    if (rdna4x_v4_jch(c, '}')) return 1;
    char k[40];
    for (;;) {
        if (!rdna4x_v4_jstr(c, k, sizeof k) || !rdna4x_v4_jch(c, ':')) return 0;
        if (strcmp(k, "mask") == 0) { if (!rdna4x_v5_ju64(c, &out->mask)) return 0; }
        else if (strcmp(k, "color_write_mask") == 0) { if (!rdna4x_v4_ju32(c, &out->color_write_mask)) return 0; }
        else if (strcmp(k, "tile_imageblock_bytes") == 0) { if (!rdna4x_v4_ju32(c, &out->tile_imageblock_bytes)) return 0; }
        else if (strcmp(k, "tile_sized") == 0) { if (!rdna4x_v4_ju32(c, &out->tile_sized)) return 0; }
        else if (strcmp(k, "writes_depth") == 0) { if (!rdna4x_v4_ju32(c, &out->writes_depth)) return 0; }
        else if (strcmp(k, "reads_barycentric") == 0) { if (!rdna4x_v4_ju32(c, &out->reads_barycentric)) return 0; }
        else if (strcmp(k, "payload_bytes") == 0) { if (!rdna4x_v4_ju32(c, &out->payload_bytes)) return 0; }
        else if (strcmp(k, "slots") == 0) {
            if (!rdna4x_v4_jch(c, '[')) return 0;
            if (!rdna4x_v4_jch(c, ']')) {
                for (;;) {
                    if (out->nslots < RDNA4X_V5_MAX_FACT_SLOTS) {
                        if (!rdna4x_v5_parse_fact_slot_obj(c, &out->slots[out->nslots++])) return 0;
                    } else if (!rdna4x_v4_jskip(c, 0)) {
                        return 0;
                    }
                    if (rdna4x_v4_jch(c, ',')) continue;
                    if (!rdna4x_v4_jch(c, ']')) return 0;
                    break;
                }
            }
        } else if (!rdna4x_v4_jskip(c, 0)) return 0;
        if (rdna4x_v4_jch(c, ',')) continue;
        return rdna4x_v4_jch(c, '}');
    }
}

/* Parse optional `v5_runtime_facts` block out of .meta.json (zeros *out when absent).
 * Returns 0 on valid metadata (whether v5_runtime_facts is present or omitted), -1 on JSON syntax error. */
static inline int rdna4x_v5_runtime_facts_parse(const char *json, size_t len,
                                                rdna4x_v5_runtime_facts_t *out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    if (!json || len < 2u) return -1;
    rdna4x_v4_jcur_t cur = { json, json + len };
    if (!rdna4x_v4_jch(&cur, '{')) return -1;
    if (rdna4x_v4_jch(&cur, '}')) return 0;
    char key[64];
    for (;;) {
        if (!rdna4x_v4_jstr(&cur, key, sizeof key) || !rdna4x_v4_jch(&cur, ':')) return -1;
        if (strcmp(key, "v5_runtime_facts") == 0) {
            if (!rdna4x_v5_parse_runtime_facts_obj(&cur, out)) return -1;
        } else if (strcmp(key, "v5_payload_bytes") == 0) {
            if (!rdna4x_v4_ju32(&cur, &out->payload_bytes)) return -1;
        } else if (!rdna4x_v4_jskip(&cur, 0)) {
            return -1;
        }
        if (rdna4x_v4_jch(&cur, ',')) continue;
        return rdna4x_v4_jch(&cur, '}') ? 0 : -1;
    }
}

/* Canonical VariantKey JSON builder (zero heap allocation; matches GarnetxV5VariantInput serde). */
typedef struct {
    char buf[RDNA4X_V5_MAX_VARIANT_JSON];
    size_t len;
    int first;
    int overflow;
} rdna4x_v5_variant_json_t;

static inline void rdna4x_v5_vj_begin(rdna4x_v5_variant_json_t *j) {
    if (!j) return;
    j->buf[0] = '{';
    j->buf[1] = '\0';
    j->len = 1u;
    j->first = 1;
    j->overflow = 0;
}

static inline void rdna4x_v5_vj_appendf(rdna4x_v5_variant_json_t *j, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static inline void rdna4x_v5_vj_appendf(rdna4x_v5_variant_json_t *j, const char *fmt, ...) {
    if (!j || j->overflow) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(j->buf + j->len, sizeof(j->buf) - j->len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof(j->buf) - j->len) {
        j->overflow = 1;
    } else {
        j->len += (size_t)n;
    }
}

static inline void rdna4x_v5_vj_key(rdna4x_v5_variant_json_t *j, const char *key) {
    if (!j || j->overflow) return;
    rdna4x_v5_vj_appendf(j, "%s\"%s\":", j->first ? "" : ",", key);
    j->first = 0;
}

static inline void rdna4x_v5_vj_bool(rdna4x_v5_variant_json_t *j, const char *key, int val) {
    if (!val) return;
    rdna4x_v5_vj_key(j, key);
    rdna4x_v5_vj_appendf(j, "true");
}

static inline void rdna4x_v5_vj_u32(rdna4x_v5_variant_json_t *j, const char *key, uint32_t val) {
    rdna4x_v5_vj_key(j, key);
    rdna4x_v5_vj_appendf(j, "%u", val);
}

static inline void rdna4x_v5_vj_str(rdna4x_v5_variant_json_t *j, const char *key, const char *val) {
    if (!val) return;
    rdna4x_v5_vj_key(j, key);
    rdna4x_v5_vj_appendf(j, "\"%s\"", val);
}

static inline const char *rdna4x_v5_stage_name(uint32_t stage) {
    switch (stage) {
        case RDNA4X_V4_STAGE_VERTEX:   return "Vertex";
        case RDNA4X_V4_STAGE_FRAGMENT: return "Fragment";
        case RDNA4X_V4_STAGE_KERNEL:   return "Kernel";
        case RDNA4X_V4_STAGE_OBJECT:   return "Object";
        case RDNA4X_V4_STAGE_MESH:     return "Mesh";
        default:                       return "Kernel";
    }
}

static inline const char *rdna4x_v5_slot_class_name(uint32_t cls) {
    switch (cls) {
        case RDNA4X_V4_SLOT_BUFFER:  return "Buffer";
        case RDNA4X_V4_SLOT_TEXTURE: return "Texture";
        case RDNA4X_V4_SLOT_SAMPLER: return "Sampler";
        default:                     return "Texture";
    }
}

static inline const char *rdna4x_v5_sampled_type_name(uint32_t ty) {
    switch (ty) {
        case RDNA4X_V5_SAMPLED_UINT:   return "Uint";
        case RDNA4X_V5_SAMPLED_SINT:   return "Sint";
        case RDNA4X_V5_SAMPLED_UINT64: return "Uint64";
        default:                       return "Float";
    }
}

static inline void rdna4x_v5_vj_slot_ref(rdna4x_v5_variant_json_t *j, uint32_t stage,
                                         uint32_t cls, uint32_t index) {
    rdna4x_v5_vj_appendf(j, "{\"stage\":\"%s\",\"class\":\"%s\",\"index\":%u}",
                         rdna4x_v5_stage_name(stage), rdna4x_v5_slot_class_name(cls), index);
}

static inline void rdna4x_v5_vj_slot_set(rdna4x_v5_variant_json_t *j, const char *key,
                                         const rdna4x_v5_fact_slot_t *slots, size_t nslots) {
    if (!slots || !nslots) return;
    rdna4x_v5_vj_key(j, key);
    rdna4x_v5_vj_appendf(j, "[");
    for (size_t i = 0u; i < nslots; ++i) {
        if (i > 0u) rdna4x_v5_vj_appendf(j, ",");
        rdna4x_v5_vj_slot_ref(j, slots[i].stage, slots[i].slot_class, slots[i].slot_index);
    }
    rdna4x_v5_vj_appendf(j, "]");
}

static inline void rdna4x_v5_vj_u32_set(rdna4x_v5_variant_json_t *j, const char *key,
                                        const uint32_t *vals, size_t nvals) {
    if (!vals || !nvals) return;
    rdna4x_v5_vj_key(j, key);
    rdna4x_v5_vj_appendf(j, "[");
    for (size_t i = 0u; i < nvals; ++i) {
        rdna4x_v5_vj_appendf(j, "%s%u", i > 0u ? "," : "", vals[i]);
    }
    rdna4x_v5_vj_appendf(j, "]");
}

static inline void rdna4x_v5_vj_amp_draws(rdna4x_v5_variant_json_t *j, int layered, int viewports) {
    rdna4x_v5_vj_key(j, "amplification_draws");
    rdna4x_v5_vj_appendf(j, "{\"layered\":%s,\"viewports\":%s}",
                         layered ? "true" : "false", viewports ? "true" : "false");
}

static inline int rdna4x_v5_vj_end(rdna4x_v5_variant_json_t *j) {
    if (!j || j->overflow) return -1;
    rdna4x_v5_vj_appendf(j, "}");
    return j->overflow ? -1 : 0;
}

static inline void rdna4x_v5_pipeline_cache_sha(char out[65], const char *base_key,
                                                const char *variant_json, size_t variant_len) {
    if (!out) return;
    gm_sha256_ctx_t ctx;
    gm_sha256_init(&ctx);
    static const char kTag[] = "garnet-v5-var:";
    gm_sha256_update(&ctx, kTag, sizeof(kTag) - 1u);
    if (base_key) gm_sha256_update(&ctx, base_key, strlen(base_key));
    gm_sha256_update(&ctx, "\0", 1u);
    if (variant_json && variant_len > 0u) gm_sha256_update(&ctx, variant_json, variant_len);
    uint8_t dig[32];
    gm_sha256_final(&ctx, dig);
    gm_hex_encode(dig, 32u, out);
}

#ifdef __cplusplus
}
#endif

/* Canonical gm2vrt_* aliases for unified runtime binding & slot allocation. */
typedef rdna4x_v4_bind_plan_t         gm2vrt_bind_plan_t;
typedef rdna4x_v4_stage_plan_t        gm2vrt_stage_plan_t;
typedef rdna4x_v4_stage_inputs_t      gm2vrt_stage_inputs_t;
typedef rdna4x_v4_set0_binding_t      gm2vrt_set0_binding_t;
typedef rdna4x_v4_push_entry_t        gm2vrt_push_entry_t;
typedef rdna4x_v4_stage_spec_t        gm2vrt_stage_spec_t;
typedef rdna4x_v4_constexpr_sampler_t gm2vrt_constexpr_sampler_t;
typedef rdna4x_v4_slot_alloc_t        gm2vrt_slot_alloc_t;
typedef rdna4x_v4_heap_caps_t         gm2vrt_heap_caps_t;
typedef rdna4x_v5_runtime_facts_t     gm2vrt_runtime_facts_t;
typedef rdna4x_v5_variant_json_t      gm2vrt_variant_json_t;

#endif /* GARNET_M2VRT_BIND_H */
