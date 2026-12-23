#define _POSIX_C_SOURCE 200809L
#include "garnet_cl_internal.h"
#include "garnet_cl_compiler.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef CL_DEVICE_BUILT_IN_KERNELS_WITH_VERSION
#define CL_DEVICE_BUILT_IN_KERNELS_WITH_VERSION 0x1062
#endif

static pthread_mutex_t g_init_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_init_attempted = false;
static bool g_init_ok = false;
static garnet_vk_instance g_vk;
static struct _cl_platform_id g_platform;
static struct _cl_device_id g_devices[GARNET_CL_MAX_DEVICES];

static const cl_name_version g_platform_exts_ver[] = {
    { CL_MAKE_VERSION(2, 0, 0), "cl_khr_icd" },
    { CL_MAKE_VERSION(1, 0, 0), "cl_khr_il_program" },
};

__attribute__((destructor)) static void garnet_cl_global_shutdown(void) {
    pthread_mutex_lock(&g_init_lock);
    if (g_init_ok) {
        garnet_vk_shutdown(&g_vk);
        g_platform.magic = 0u;
        for (uint32_t i = 0u; i < GARNET_CL_MAX_DEVICES; ++i) {
            g_devices[i].magic = 0u;
        }
        g_init_ok = false;
    }
    g_init_attempted = false;
    pthread_mutex_unlock(&g_init_lock);
}

bool garnet_cl_ensure_init(void) {
    pthread_mutex_lock(&g_init_lock);
    if (!g_init_attempted) {
        g_init_attempted = true;
        if (garnet_vk_init(&g_vk)) {
            g_platform.dispatch = &garnet_cl_icd_dispatch_table;
            g_platform.magic = GARNET_MAGIC_PLATFORM;
            for (uint32_t i = 0u; i < g_vk.device_count; ++i) {
                g_devices[i].dispatch = &garnet_cl_icd_dispatch_table;
                g_devices[i].magic = GARNET_MAGIC_DEVICE;
                g_devices[i].platform = &g_platform;
                g_devices[i].vk = &g_vk.devices[i];
                g_devices[i].index = i;
            }
            g_init_ok = true;
        }
    }
    const bool ok = g_init_ok;
    pthread_mutex_unlock(&g_init_lock);
    return ok;
}

cl_platform_id garnet_cl_get_platform(void) {
    return garnet_cl_ensure_init() ? &g_platform : NULL;
}

cl_uint garnet_cl_get_device_count(void) {
    return garnet_cl_ensure_init() ? g_vk.device_count : 0u;
}

cl_device_id garnet_cl_get_device(cl_uint index) {
    if (!garnet_cl_ensure_init() || index >= g_vk.device_count) return NULL;
    return &g_devices[index];
}

bool garnet_cl_valid_platform(cl_platform_id p) {
    return p != NULL && p == &g_platform && p->magic == GARNET_MAGIC_PLATFORM;
}

bool garnet_cl_valid_device(cl_device_id d) {
    return d != NULL && d->magic == GARNET_MAGIC_DEVICE && d->vk != NULL;
}

bool garnet_cl_valid_context(cl_context c) {
    return c != NULL && c->magic == GARNET_MAGIC_CONTEXT;
}

bool garnet_cl_valid_queue(cl_command_queue q) {
    return q != NULL && q->magic == GARNET_MAGIC_QUEUE && garnet_cl_valid_context(q->context) &&
           garnet_cl_valid_device(q->device);
}

bool garnet_cl_valid_mem(cl_mem m) {
    return m != NULL && m->magic == GARNET_MAGIC_MEM;
}

bool garnet_cl_valid_program(cl_program p) {
    return p != NULL && p->magic == GARNET_MAGIC_PROGRAM;
}

bool garnet_cl_valid_kernel(cl_kernel k) {
    return k != NULL && k->magic == GARNET_MAGIC_KERNEL;
}

bool garnet_cl_valid_event(cl_event e) {
    return e != NULL && e->magic == GARNET_MAGIC_EVENT;
}

bool garnet_cl_valid_sampler(cl_sampler s) {
    return s != NULL && s->magic == GARNET_MAGIC_SAMPLER;
}

cl_int garnet_cl_copy_info(const void *src, size_t src_size, size_t dst_size, void *dst, size_t *dst_size_ret) {
    if (dst_size_ret) *dst_size_ret = src_size;
    if (dst) {
        if (dst_size < src_size) return CL_INVALID_VALUE;
        if (src_size > 0u && src) memcpy(dst, src, src_size);
    }
    return CL_SUCCESS;
}

bool garnet_cl_context_has_device(cl_context ctx, cl_device_id dev) {
    if (!garnet_cl_valid_context(ctx) || !garnet_cl_valid_device(dev)) return false;
    for (cl_uint i = 0u; i < ctx->num_devices; ++i) {
        if (ctx->devices[i] == dev) return true;
    }
    return false;
}

garnet_vk_device *garnet_cl_context_primary_vk(cl_context ctx) {
    if (!garnet_cl_valid_context(ctx) || ctx->num_devices == 0u || !ctx->devices[0]) return NULL;
    return ctx->devices[0]->vk;
}

/* Platform API */

cl_int clIcdGetPlatformIDsKHR(cl_uint num_entries, cl_platform_id *platforms, cl_uint *num_platforms) {
    if ((!platforms && !num_platforms) || (platforms && num_entries == 0u)) return CL_INVALID_VALUE;
    if (!garnet_cl_ensure_init()) {
        if (num_platforms) *num_platforms = 0u;
        return CL_PLATFORM_NOT_FOUND_KHR;
    }
    if (platforms && num_entries >= 1u) platforms[0] = &g_platform;
    if (num_platforms) *num_platforms = 1u;
    return CL_SUCCESS;
}

cl_int clGetPlatformIDs(cl_uint num_entries, cl_platform_id *platforms, cl_uint *num_platforms) {
    if ((!platforms && !num_platforms) || (platforms && num_entries == 0u)) return CL_INVALID_VALUE;
    if (!garnet_cl_ensure_init()) {
        if (num_platforms) *num_platforms = 0u;
        return CL_SUCCESS;
    }
    if (platforms && num_entries >= 1u) platforms[0] = &g_platform;
    if (num_platforms) *num_platforms = 1u;
    return CL_SUCCESS;
}

cl_int clGetPlatformInfo(cl_platform_id platform, cl_platform_info param_name, size_t param_value_size,
                         void *param_value, size_t *param_value_size_ret) {
    if (!garnet_cl_ensure_init()) return CL_INVALID_PLATFORM;
    if (!platform) platform = &g_platform;
    if (!garnet_cl_valid_platform(platform)) return CL_INVALID_PLATFORM;

    switch (param_name) {
        case CL_PLATFORM_PROFILE: {
            static const char s[] = "FULL_PROFILE";
            return garnet_cl_copy_info(s, sizeof(s), param_value_size, param_value, param_value_size_ret);
        }
        case CL_PLATFORM_VERSION: {
            static const char s[] = "OpenCL 3.0 Garnet Vulkan";
            return garnet_cl_copy_info(s, sizeof(s), param_value_size, param_value, param_value_size_ret);
        }
        case CL_PLATFORM_NUMERIC_VERSION: {
            const cl_version v = CL_MAKE_VERSION(3, 0, 0);
            return garnet_cl_copy_info(&v, sizeof(v), param_value_size, param_value, param_value_size_ret);
        }
        case CL_PLATFORM_NAME: {
            static const char s[] = "Garnet OpenCL 3.0";
            return garnet_cl_copy_info(s, sizeof(s), param_value_size, param_value, param_value_size_ret);
        }
        case CL_PLATFORM_VENDOR: {
            static const char s[] = "Garnet";
            return garnet_cl_copy_info(s, sizeof(s), param_value_size, param_value, param_value_size_ret);
        }
        case CL_PLATFORM_EXTENSIONS: {
            static const char s[] = "cl_khr_icd cl_khr_il_program";
            return garnet_cl_copy_info(s, sizeof(s), param_value_size, param_value, param_value_size_ret);
        }
        case CL_PLATFORM_EXTENSIONS_WITH_VERSION:
            return garnet_cl_copy_info(g_platform_exts_ver, sizeof(g_platform_exts_ver), param_value_size, param_value,
                                       param_value_size_ret);
        case CL_PLATFORM_HOST_TIMER_RESOLUTION: {
            const cl_ulong ns = 1u;
            return garnet_cl_copy_info(&ns, sizeof(ns), param_value_size, param_value, param_value_size_ret);
        }
        case CL_PLATFORM_ICD_SUFFIX_KHR: {
            static const char s[] = "GARNET";
            return garnet_cl_copy_info(s, sizeof(s), param_value_size, param_value, param_value_size_ret);
        }
        default:
            return CL_INVALID_VALUE;
    }
}

void *clGetExtensionFunctionAddressForPlatform(cl_platform_id platform, const char *func_name) {
    if (!func_name) return NULL;
    if (platform && !garnet_cl_valid_platform(platform)) return NULL;
    if (strcmp(func_name, "clIcdGetPlatformIDsKHR") == 0) return (void *)&clIcdGetPlatformIDsKHR;
    if (strcmp(func_name, "clCreateProgramWithILKHR") == 0) return (void *)&clCreateProgramWithIL;
    if (strcmp(func_name, "clGetKernelSubGroupInfoKHR") == 0) return (void *)&clGetKernelSubGroupInfo;
    return NULL;
}

void *clGetExtensionFunctionAddress(const char *func_name) {
    return clGetExtensionFunctionAddressForPlatform(NULL, func_name);
}

/* Device API */

cl_int clGetDeviceIDs(cl_platform_id platform, cl_device_type device_type, cl_uint num_entries, cl_device_id *devices,
                      cl_uint *num_devices) {
    if (!garnet_cl_ensure_init()) return CL_DEVICE_NOT_FOUND;
    if (!platform) platform = &g_platform;
    if (!garnet_cl_valid_platform(platform)) return CL_INVALID_PLATFORM;

    const cl_device_type valid_mask = CL_DEVICE_TYPE_DEFAULT | CL_DEVICE_TYPE_CPU | CL_DEVICE_TYPE_GPU |
                                      CL_DEVICE_TYPE_ACCELERATOR | CL_DEVICE_TYPE_CUSTOM | CL_DEVICE_TYPE_ALL;
    if (device_type == 0u || (device_type & ~valid_mask) != 0u) return CL_INVALID_DEVICE_TYPE;
    if ((devices && num_entries == 0u) || (!devices && !num_devices)) return CL_INVALID_VALUE;

    const bool match_gpu =
        (device_type & (CL_DEVICE_TYPE_GPU | CL_DEVICE_TYPE_DEFAULT)) != 0u || device_type == CL_DEVICE_TYPE_ALL;
    if (!match_gpu || g_vk.device_count == 0u) {
        if (num_devices) *num_devices = 0u;
        return CL_DEVICE_NOT_FOUND;
    }

    if (num_devices) *num_devices = g_vk.device_count;
    if (devices) {
        const cl_uint n = num_entries < g_vk.device_count ? num_entries : g_vk.device_count;
        for (cl_uint i = 0u; i < n; ++i) devices[i] = &g_devices[i];
    }
    return CL_SUCCESS;
}

static size_t build_device_ext_versions(const garnet_vk_device *vk, cl_name_version *out, size_t cap) {
    size_t n = 0u;
#define ADD_EXT(maj, min, pat, nm)                                    \
    do {                                                              \
        if (n < cap) {                                                \
            out[n].version = CL_MAKE_VERSION((maj), (min), (pat));    \
            snprintf(out[n].name, sizeof(out[n].name), "%s", (nm));   \
            n++;                                                      \
        }                                                             \
    } while (0)

    ADD_EXT(2, 0, 0, "cl_khr_icd");
    ADD_EXT(1, 0, 0, "cl_khr_il_program");
    ADD_EXT(1, 0, 0, "cl_khr_byte_addressable_store");
    ADD_EXT(1, 0, 0, "cl_khr_global_int32_base_atomics");
    ADD_EXT(1, 0, 0, "cl_khr_global_int32_extended_atomics");
    ADD_EXT(1, 0, 0, "cl_khr_local_int32_base_atomics");
    ADD_EXT(1, 0, 0, "cl_khr_local_int32_extended_atomics");
    if (vk->has_fp16) ADD_EXT(1, 0, 0, "cl_khr_fp16");
    if (vk->has_fp64) ADD_EXT(1, 0, 0, "cl_khr_fp64");
    if (vk->has_int64_atomics) {
        ADD_EXT(1, 0, 0, "cl_khr_int64_base_atomics");
        ADD_EXT(1, 0, 0, "cl_khr_int64_extended_atomics");
    }
    if (vk->has_subgroups) ADD_EXT(1, 0, 0, "cl_khr_subgroups");
#undef ADD_EXT
    return n;
}

cl_int clGetDeviceInfo(cl_device_id device, cl_device_info param_name, size_t param_value_size, void *param_value,
                       size_t *param_value_size_ret) {
    if (!garnet_cl_valid_device(device)) return CL_INVALID_DEVICE;
    const garnet_vk_device *vk = device->vk;

#define RET_VAL(type, expr)                                                                  \
    do {                                                                                     \
        const type _v = (expr);                                                              \
        return garnet_cl_copy_info(&_v, sizeof(_v), param_value_size, param_value, param_value_size_ret); \
    } while (0)

    switch (param_name) {
        case CL_DEVICE_TYPE:
            RET_VAL(cl_device_type, CL_DEVICE_TYPE_GPU);
        case CL_DEVICE_VENDOR_ID:
            RET_VAL(cl_uint, vk->vendor_id);
        case CL_DEVICE_MAX_COMPUTE_UNITS:
            RET_VAL(cl_uint, vk->compute_units);
        case CL_DEVICE_MAX_WORK_ITEM_DIMENSIONS:
            RET_VAL(cl_uint, 3u);
        case CL_DEVICE_MAX_WORK_GROUP_SIZE:
            RET_VAL(size_t, (size_t)vk->max_work_group_size);
        case CL_DEVICE_MAX_WORK_ITEM_SIZES: {
            const size_t sz[3] = { vk->max_work_item_sizes[0], vk->max_work_item_sizes[1], vk->max_work_item_sizes[2] };
            return garnet_cl_copy_info(sz, sizeof(sz), param_value_size, param_value, param_value_size_ret);
        }
        case CL_DEVICE_PREFERRED_VECTOR_WIDTH_CHAR:
        case CL_DEVICE_PREFERRED_VECTOR_WIDTH_SHORT:
        case CL_DEVICE_PREFERRED_VECTOR_WIDTH_INT:
        case CL_DEVICE_PREFERRED_VECTOR_WIDTH_LONG:
        case CL_DEVICE_PREFERRED_VECTOR_WIDTH_FLOAT:
        case CL_DEVICE_NATIVE_VECTOR_WIDTH_CHAR:
        case CL_DEVICE_NATIVE_VECTOR_WIDTH_SHORT:
        case CL_DEVICE_NATIVE_VECTOR_WIDTH_INT:
        case CL_DEVICE_NATIVE_VECTOR_WIDTH_LONG:
        case CL_DEVICE_NATIVE_VECTOR_WIDTH_FLOAT:
            RET_VAL(cl_uint, 1u);
        case CL_DEVICE_PREFERRED_VECTOR_WIDTH_HALF:
        case CL_DEVICE_NATIVE_VECTOR_WIDTH_HALF:
            RET_VAL(cl_uint, vk->has_fp16 ? 2u : 0u);
        case CL_DEVICE_PREFERRED_VECTOR_WIDTH_DOUBLE:
        case CL_DEVICE_NATIVE_VECTOR_WIDTH_DOUBLE:
            RET_VAL(cl_uint, vk->has_fp64 ? 1u : 0u);
        case CL_DEVICE_MAX_CLOCK_FREQUENCY:
            RET_VAL(cl_uint, vk->max_clock_mhz);
        case CL_DEVICE_ADDRESS_BITS:
            /* the size of size_t in kernels: clspv targets 32-bit addressing unless told otherwise */
            RET_VAL(cl_uint, 32u);
        case CL_DEVICE_MAX_READ_IMAGE_ARGS:
            RET_VAL(cl_uint, 128u);
        case CL_DEVICE_MAX_WRITE_IMAGE_ARGS:
        case CL_DEVICE_MAX_READ_WRITE_IMAGE_ARGS:
            RET_VAL(cl_uint, 64u);
        case CL_DEVICE_MAX_MEM_ALLOC_SIZE:
            RET_VAL(cl_ulong, vk->max_mem_alloc_size);
        case CL_DEVICE_IMAGE2D_MAX_WIDTH:
        case CL_DEVICE_IMAGE2D_MAX_HEIGHT:
            RET_VAL(size_t, vk->max_image2d_dim);
        case CL_DEVICE_IMAGE3D_MAX_WIDTH:
        case CL_DEVICE_IMAGE3D_MAX_HEIGHT:
        case CL_DEVICE_IMAGE3D_MAX_DEPTH:
            RET_VAL(size_t, vk->max_image3d_dim);
        case CL_DEVICE_IMAGE_SUPPORT:
            RET_VAL(cl_bool, CL_TRUE);
        case CL_DEVICE_IMAGE_MAX_BUFFER_SIZE:
            RET_VAL(size_t, 65536u);
        case CL_DEVICE_IMAGE_MAX_ARRAY_SIZE:
            RET_VAL(size_t, vk->max_image_array_layers);
        case CL_DEVICE_IMAGE_PITCH_ALIGNMENT:
            RET_VAL(cl_uint, 256u);
        case CL_DEVICE_IMAGE_BASE_ADDRESS_ALIGNMENT:
            RET_VAL(cl_uint, 256u);
        case CL_DEVICE_MAX_PARAMETER_SIZE:
            RET_VAL(size_t, vk->max_push_constant_size >= 1024u ? vk->max_push_constant_size : 1024u);
        case CL_DEVICE_MAX_SAMPLERS:
            RET_VAL(cl_uint, 16u);
        case CL_DEVICE_MEM_BASE_ADDR_ALIGN:
            RET_VAL(cl_uint, vk->mem_base_addr_align_bits);
        case CL_DEVICE_MIN_DATA_TYPE_ALIGN_SIZE:
            RET_VAL(cl_uint, 128u);
        case CL_DEVICE_SINGLE_FP_CONFIG:
            RET_VAL(cl_device_fp_config, CL_FP_DENORM | CL_FP_INF_NAN | CL_FP_ROUND_TO_NEAREST | CL_FP_ROUND_TO_ZERO |
                                             CL_FP_ROUND_TO_INF | CL_FP_FMA);
        case CL_DEVICE_HALF_FP_CONFIG:
            RET_VAL(cl_device_fp_config,
                    vk->has_fp16 ? (CL_FP_DENORM | CL_FP_INF_NAN | CL_FP_ROUND_TO_NEAREST | CL_FP_FMA) : 0u);
        case CL_DEVICE_DOUBLE_FP_CONFIG:
            RET_VAL(cl_device_fp_config,
                    vk->has_fp64 ? (CL_FP_DENORM | CL_FP_INF_NAN | CL_FP_ROUND_TO_NEAREST | CL_FP_ROUND_TO_ZERO |
                                    CL_FP_ROUND_TO_INF | CL_FP_FMA)
                                 : 0u);
        case CL_DEVICE_GLOBAL_MEM_CACHE_TYPE:
            RET_VAL(cl_device_mem_cache_type, CL_READ_WRITE_CACHE);
        case CL_DEVICE_GLOBAL_MEM_CACHELINE_SIZE:
            RET_VAL(cl_uint, 64u);
        case CL_DEVICE_GLOBAL_MEM_CACHE_SIZE:
            RET_VAL(cl_ulong, 256ull * 1024ull);
        case CL_DEVICE_GLOBAL_MEM_SIZE:
            RET_VAL(cl_ulong, vk->global_mem_size);
        case CL_DEVICE_MAX_CONSTANT_BUFFER_SIZE:
            RET_VAL(cl_ulong, vk->max_constant_buf_size);
        case CL_DEVICE_MAX_CONSTANT_ARGS:
            RET_VAL(cl_uint, 8u);
        case CL_DEVICE_LOCAL_MEM_TYPE:
            RET_VAL(cl_device_local_mem_type, CL_LOCAL);
        case CL_DEVICE_LOCAL_MEM_SIZE:
            RET_VAL(cl_ulong, vk->local_mem_size);
        case CL_DEVICE_ERROR_CORRECTION_SUPPORT:
            RET_VAL(cl_bool, CL_FALSE);
        case CL_DEVICE_HOST_UNIFIED_MEMORY:
            RET_VAL(cl_bool, vk->unified_memory ? CL_TRUE : CL_FALSE);
        case CL_DEVICE_PROFILING_TIMER_RESOLUTION:
            RET_VAL(size_t, vk->timestamp_period_ns >= 1.0f ? (size_t)vk->timestamp_period_ns : 1u);
        case CL_DEVICE_ENDIAN_LITTLE:
        case CL_DEVICE_AVAILABLE:
            RET_VAL(cl_bool, CL_TRUE);
        case CL_DEVICE_COMPILER_AVAILABLE:
        case CL_DEVICE_LINKER_AVAILABLE:
            RET_VAL(cl_bool, garnet_cl_compiler_available(NULL, 0u) ? CL_TRUE : CL_FALSE);
        case CL_DEVICE_EXECUTION_CAPABILITIES:
            RET_VAL(cl_device_exec_capabilities, CL_EXEC_KERNEL);
        case CL_DEVICE_QUEUE_ON_HOST_PROPERTIES:
            RET_VAL(cl_command_queue_properties, CL_QUEUE_OUT_OF_ORDER_EXEC_MODE_ENABLE | CL_QUEUE_PROFILING_ENABLE);
        case CL_DEVICE_NAME:
            return garnet_cl_copy_info(vk->device_name, strlen(vk->device_name) + 1u, param_value_size, param_value,
                                       param_value_size_ret);
        case CL_DEVICE_VENDOR:
            return garnet_cl_copy_info(vk->vendor_name, strlen(vk->vendor_name) + 1u, param_value_size, param_value,
                                       param_value_size_ret);
        case CL_DRIVER_VERSION:
            return garnet_cl_copy_info(vk->driver_version, strlen(vk->driver_version) + 1u, param_value_size,
                                       param_value, param_value_size_ret);
        case CL_DEVICE_PROFILE: {
            static const char s[] = "FULL_PROFILE";
            return garnet_cl_copy_info(s, sizeof(s), param_value_size, param_value, param_value_size_ret);
        }
        case CL_DEVICE_VERSION: {
            static const char s[] = "OpenCL 3.0 Garnet";
            return garnet_cl_copy_info(s, sizeof(s), param_value_size, param_value, param_value_size_ret);
        }
        case CL_DEVICE_NUMERIC_VERSION:
            RET_VAL(cl_version, CL_MAKE_VERSION(3, 0, 0));
        case CL_DEVICE_OPENCL_C_VERSION: {
            static const char s[] = "OpenCL C 1.2 ";
            return garnet_cl_copy_info(s, sizeof(s), param_value_size, param_value, param_value_size_ret);
        }
        case CL_DEVICE_OPENCL_C_ALL_VERSIONS: {
            static const cl_name_version vers[] = {
                { CL_MAKE_VERSION(1, 0, 0), "OpenCL C" },
                { CL_MAKE_VERSION(1, 1, 0), "OpenCL C" },
                { CL_MAKE_VERSION(1, 2, 0), "OpenCL C" },
                { CL_MAKE_VERSION(3, 0, 0), "OpenCL C" },
            };
            return garnet_cl_copy_info(vers, sizeof(vers), param_value_size, param_value, param_value_size_ret);
        }
        case CL_DEVICE_OPENCL_C_FEATURES: {
            cl_name_version feats[12];
            size_t n = 0u;
#define ADD_FEAT(name_str)                                                     \
    do {                                                                       \
        if (n < (sizeof(feats) / sizeof(feats[0]))) {                          \
            feats[n].version = CL_MAKE_VERSION(3, 0, 0);                       \
            snprintf(feats[n].name, sizeof(feats[n].name), "%s", (name_str));  \
            ++n;                                                               \
        }                                                                      \
    } while (0)
            ADD_FEAT("__opencl_c_int64");
            ADD_FEAT("__opencl_c_images");
            ADD_FEAT("__opencl_c_3d_image_writes");
            ADD_FEAT("__opencl_c_atomic_order_acq_rel");
            ADD_FEAT("__opencl_c_atomic_scope_device");
            if (vk->has_fp16) ADD_FEAT("__opencl_c_fp16");
            if (vk->has_fp64) ADD_FEAT("__opencl_c_fp64");
            if (vk->has_subgroups) ADD_FEAT("__opencl_c_subgroups");
#undef ADD_FEAT
            return garnet_cl_copy_info(feats, n * sizeof(feats[0]), param_value_size, param_value,
                                       param_value_size_ret);
        }
        case CL_DEVICE_EXTENSIONS:
            return garnet_cl_copy_info(vk->extensions_str, strlen(vk->extensions_str) + 1u, param_value_size,
                                       param_value, param_value_size_ret);
        case CL_DEVICE_EXTENSIONS_WITH_VERSION: {
            cl_name_version exts[16];
            const size_t n = build_device_ext_versions(vk, exts, 16u);
            return garnet_cl_copy_info(exts, n * sizeof(exts[0]), param_value_size, param_value, param_value_size_ret);
        }
        case CL_DEVICE_IL_VERSION: {
            static const char s[] = "SPIR-V_1.5 SPIR-V_1.4 SPIR-V_1.3 SPIR-V_1.0";
            return garnet_cl_copy_info(s, sizeof(s), param_value_size, param_value, param_value_size_ret);
        }
        case CL_DEVICE_ILS_WITH_VERSION: {
            static const cl_name_version ils[] = {
                { CL_MAKE_VERSION(1, 0, 0), "SPIR-V" },
                { CL_MAKE_VERSION(1, 3, 0), "SPIR-V" },
                { CL_MAKE_VERSION(1, 4, 0), "SPIR-V" },
                { CL_MAKE_VERSION(1, 5, 0), "SPIR-V" },
            };
            return garnet_cl_copy_info(ils, sizeof(ils), param_value_size, param_value, param_value_size_ret);
        }
        case CL_DEVICE_PLATFORM:
            RET_VAL(cl_platform_id, device->platform);
        case CL_DEVICE_PARENT_DEVICE:
            RET_VAL(cl_device_id, NULL);
        case CL_DEVICE_PARTITION_MAX_SUB_DEVICES:
            RET_VAL(cl_uint, 0u);
        case CL_DEVICE_PARTITION_PROPERTIES:
        case CL_DEVICE_PARTITION_TYPE: {
            const cl_device_partition_property none = 0;
            return garnet_cl_copy_info(&none, sizeof(none), param_value_size, param_value, param_value_size_ret);
        }
        case CL_DEVICE_PARTITION_AFFINITY_DOMAIN:
            RET_VAL(cl_device_affinity_domain, 0u);
        case CL_DEVICE_REFERENCE_COUNT:
            RET_VAL(cl_uint, 1u);
        case CL_DEVICE_PREFERRED_INTEROP_USER_SYNC:
            RET_VAL(cl_bool, CL_TRUE);
        case CL_DEVICE_PRINTF_BUFFER_SIZE:
            RET_VAL(size_t, 1024u * 1024u);
        case CL_DEVICE_BUILT_IN_KERNELS: {
            static const char s[] = "";
            return garnet_cl_copy_info(s, sizeof(s), param_value_size, param_value, param_value_size_ret);
        }
        case CL_DEVICE_BUILT_IN_KERNELS_WITH_VERSION:
            return garnet_cl_copy_info(NULL, 0u, param_value_size, param_value, param_value_size_ret);
        case CL_DEVICE_MAX_NUM_SUB_GROUPS:
            RET_VAL(cl_uint,
                    (vk->has_subgroups && vk->subgroup_size > 0u) ? (vk->max_work_group_size / vk->subgroup_size) : 0u);
        case CL_DEVICE_SUB_GROUP_INDEPENDENT_FORWARD_PROGRESS:
            RET_VAL(cl_bool, CL_FALSE);
        case CL_DEVICE_ATOMIC_MEMORY_CAPABILITIES:
        case CL_DEVICE_ATOMIC_FENCE_CAPABILITIES:
            RET_VAL(cl_device_atomic_capabilities,
                    CL_DEVICE_ATOMIC_ORDER_RELAXED | CL_DEVICE_ATOMIC_ORDER_ACQ_REL | CL_DEVICE_ATOMIC_SCOPE_WORK_ITEM |
                        CL_DEVICE_ATOMIC_SCOPE_WORK_GROUP | CL_DEVICE_ATOMIC_SCOPE_DEVICE);
        case CL_DEVICE_NON_UNIFORM_WORK_GROUP_SUPPORT:
        case CL_DEVICE_WORK_GROUP_COLLECTIVE_FUNCTIONS_SUPPORT:
        case CL_DEVICE_GENERIC_ADDRESS_SPACE_SUPPORT:
        case CL_DEVICE_PIPE_SUPPORT:
            RET_VAL(cl_bool, CL_FALSE);
        case CL_DEVICE_DEVICE_ENQUEUE_CAPABILITIES:
            RET_VAL(cl_device_device_enqueue_capabilities, 0u);
        case CL_DEVICE_SVM_CAPABILITIES:
            RET_VAL(cl_device_svm_capabilities, 0u);
        case CL_DEVICE_QUEUE_ON_DEVICE_PROPERTIES:
            RET_VAL(cl_command_queue_properties, 0u);
        case CL_DEVICE_QUEUE_ON_DEVICE_PREFERRED_SIZE:
        case CL_DEVICE_QUEUE_ON_DEVICE_MAX_SIZE:
        case CL_DEVICE_MAX_ON_DEVICE_QUEUES:
        case CL_DEVICE_MAX_ON_DEVICE_EVENTS:
        case CL_DEVICE_MAX_PIPE_ARGS:
        case CL_DEVICE_PIPE_MAX_ACTIVE_RESERVATIONS:
        case CL_DEVICE_PIPE_MAX_PACKET_SIZE:
        case CL_DEVICE_PREFERRED_PLATFORM_ATOMIC_ALIGNMENT:
        case CL_DEVICE_PREFERRED_GLOBAL_ATOMIC_ALIGNMENT:
        case CL_DEVICE_PREFERRED_LOCAL_ATOMIC_ALIGNMENT:
            RET_VAL(cl_uint, 0u);
        case CL_DEVICE_MAX_GLOBAL_VARIABLE_SIZE:
        case CL_DEVICE_GLOBAL_VARIABLE_PREFERRED_TOTAL_SIZE:
            RET_VAL(size_t, 0u);
        case CL_DEVICE_LATEST_CONFORMANCE_VERSION_PASSED: {
            static const char s[] = "";
            return garnet_cl_copy_info(s, sizeof(s), param_value_size, param_value, param_value_size_ret);
        }
        default:
            return CL_INVALID_VALUE;
    }
#undef RET_VAL
}

cl_int clRetainDevice(cl_device_id device) {
    return garnet_cl_valid_device(device) ? CL_SUCCESS : CL_INVALID_DEVICE;
}

cl_int clReleaseDevice(cl_device_id device) {
    return garnet_cl_valid_device(device) ? CL_SUCCESS : CL_INVALID_DEVICE;
}

cl_int clGetDeviceAndHostTimer(cl_device_id device, cl_ulong *device_timestamp, cl_ulong *host_timestamp) {
    if (!garnet_cl_valid_device(device)) return CL_INVALID_DEVICE;
    if (!device_timestamp || !host_timestamp) return CL_INVALID_VALUE;
    const cl_ulong now = garnet_cl_monotonic_ns();
    *device_timestamp = now;
    *host_timestamp = now;
    return CL_SUCCESS;
}

cl_int clGetHostTimer(cl_device_id device, cl_ulong *host_timestamp) {
    if (!garnet_cl_valid_device(device)) return CL_INVALID_DEVICE;
    if (!host_timestamp) return CL_INVALID_VALUE;
    *host_timestamp = garnet_cl_monotonic_ns();
    return CL_SUCCESS;
}

/* Context API */

static cl_int validate_context_properties(const cl_context_properties *props, cl_platform_id *platform_out,
                                          size_t *count_out) {
    *platform_out = &g_platform;
    *count_out = 0u;
    if (!props) return CL_SUCCESS;

    bool seen_platform = false;
    bool seen_sync = false;
    size_t i = 0u;
    while (props[i] != 0) {
        const cl_context_properties key = props[i];
        const cl_context_properties val = props[i + 1u];
        if (key == CL_CONTEXT_PLATFORM) {
            if (seen_platform) return CL_INVALID_PROPERTY;
            seen_platform = true;
            cl_platform_id p = (cl_platform_id)(intptr_t)val;
            if (!garnet_cl_valid_platform(p)) return CL_INVALID_PLATFORM;
            *platform_out = p;
        } else if (key == CL_CONTEXT_INTEROP_USER_SYNC) {
            if (seen_sync || (val != CL_FALSE && val != CL_TRUE)) return CL_INVALID_PROPERTY;
            seen_sync = true;
        } else {
            return CL_INVALID_PROPERTY;
        }
        i += 2u;
        if (i > 64u) return CL_INVALID_PROPERTY;
    }
    *count_out = i + 1u;
    return CL_SUCCESS;
}

cl_context clCreateContext(const cl_context_properties *properties, cl_uint num_devices, const cl_device_id *devices,
                           void (*pfn_notify)(const char *, const void *, size_t, void *), void *user_data,
                           cl_int *errcode_ret) {
    if (!garnet_cl_ensure_init()) {
        if (errcode_ret) *errcode_ret = CL_INVALID_PLATFORM;
        return NULL;
    }
    if (!devices || num_devices == 0u || num_devices > GARNET_CL_MAX_DEVICES || (!pfn_notify && user_data)) {
        if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
        return NULL;
    }

    cl_platform_id plat = NULL;
    size_t prop_count = 0u;
    const cl_int perr = validate_context_properties(properties, &plat, &prop_count);
    if (perr != CL_SUCCESS) {
        if (errcode_ret) *errcode_ret = perr;
        return NULL;
    }

    for (cl_uint i = 0u; i < num_devices; ++i) {
        if (!garnet_cl_valid_device(devices[i])) {
            if (errcode_ret) *errcode_ret = CL_INVALID_DEVICE;
            return NULL;
        }
    }

    struct _cl_context *ctx = (struct _cl_context *)calloc(1u, sizeof(*ctx));
    if (!ctx) {
        if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY;
        return NULL;
    }
    if (prop_count > 0u) {
        ctx->properties = (cl_context_properties *)malloc(prop_count * sizeof(cl_context_properties));
        if (!ctx->properties) {
            free(ctx);
            if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY;
            return NULL;
        }
        memcpy(ctx->properties, properties, prop_count * sizeof(cl_context_properties));
        ctx->property_count = prop_count;
    }

    ctx->dispatch = &garnet_cl_icd_dispatch_table;
    ctx->magic = GARNET_MAGIC_CONTEXT;
    atomic_init(&ctx->refcount, 1u);
    pthread_mutex_init(&ctx->lock, NULL);
    ctx->platform = plat;
    ctx->num_devices = num_devices;
    for (cl_uint i = 0u; i < num_devices; ++i) ctx->devices[i] = devices[i];
    ctx->pfn_notify = pfn_notify;
    ctx->user_data = user_data;

    if (errcode_ret) *errcode_ret = CL_SUCCESS;
    return ctx;
}

cl_context clCreateContextFromType(const cl_context_properties *properties, cl_device_type device_type,
                                   void (*pfn_notify)(const char *, const void *, size_t, void *), void *user_data,
                                   cl_int *errcode_ret) {
    if (!garnet_cl_ensure_init()) {
        if (errcode_ret) *errcode_ret = CL_INVALID_PLATFORM;
        return NULL;
    }
    cl_platform_id plat = NULL;
    size_t prop_count = 0u;
    const cl_int perr = validate_context_properties(properties, &plat, &prop_count);
    if (perr != CL_SUCCESS) {
        if (errcode_ret) *errcode_ret = perr;
        return NULL;
    }

    cl_device_id devs[GARNET_CL_MAX_DEVICES];
    cl_uint n = 0u;
    const cl_int derr = clGetDeviceIDs(plat, device_type, GARNET_CL_MAX_DEVICES, devs, &n);
    if (derr != CL_SUCCESS || n == 0u) {
        if (errcode_ret) *errcode_ret = derr != CL_SUCCESS ? derr : CL_DEVICE_NOT_FOUND;
        return NULL;
    }
    return clCreateContext(properties, n, devs, pfn_notify, user_data, errcode_ret);
}

cl_int clRetainContext(cl_context context) {
    if (!garnet_cl_valid_context(context)) return CL_INVALID_CONTEXT;
    atomic_fetch_add_explicit(&context->refcount, 1u, memory_order_relaxed);
    return CL_SUCCESS;
}

cl_int clReleaseContext(cl_context context) {
    if (!garnet_cl_valid_context(context)) return CL_INVALID_CONTEXT;
    if (atomic_fetch_sub_explicit(&context->refcount, 1u, memory_order_acq_rel) == 1u) {
        for (int i = (int)context->dtor_cb_count - 1; i >= 0; --i) {
            if (context->dtor_cbs[i].fn) context->dtor_cbs[i].fn(context, context->dtor_cbs[i].user_data);
        }
        pthread_mutex_destroy(&context->lock);
        free(context->properties);
        context->magic = 0u;
        free(context);
    }
    return CL_SUCCESS;
}

cl_int clGetContextInfo(cl_context context, cl_context_info param_name, size_t param_value_size, void *param_value,
                        size_t *param_value_size_ret) {
    if (!garnet_cl_valid_context(context)) return CL_INVALID_CONTEXT;
    switch (param_name) {
        case CL_CONTEXT_REFERENCE_COUNT: {
            const cl_uint rc = atomic_load_explicit(&context->refcount, memory_order_relaxed);
            return garnet_cl_copy_info(&rc, sizeof(rc), param_value_size, param_value, param_value_size_ret);
        }
        case CL_CONTEXT_NUM_DEVICES:
            return garnet_cl_copy_info(&context->num_devices, sizeof(context->num_devices), param_value_size,
                                       param_value, param_value_size_ret);
        case CL_CONTEXT_DEVICES:
            return garnet_cl_copy_info(context->devices, context->num_devices * sizeof(cl_device_id), param_value_size,
                                       param_value, param_value_size_ret);
        case CL_CONTEXT_PROPERTIES:
            return garnet_cl_copy_info(context->properties, context->property_count * sizeof(cl_context_properties),
                                       param_value_size, param_value, param_value_size_ret);
        default:
            return CL_INVALID_VALUE;
    }
}

cl_int clSetContextDestructorCallback(cl_context context, void (*pfn_notify)(cl_context, void *), void *user_data) {
    if (!garnet_cl_valid_context(context)) return CL_INVALID_CONTEXT;
    if (!pfn_notify) return CL_INVALID_VALUE;
    pthread_mutex_lock(&context->lock);
    if (context->dtor_cb_count >= GARNET_CL_MAX_DTOR_CBS) {
        pthread_mutex_unlock(&context->lock);
        return CL_OUT_OF_HOST_MEMORY;
    }
    context->dtor_cbs[context->dtor_cb_count].fn = pfn_notify;
    context->dtor_cbs[context->dtor_cb_count].user_data = user_data;
    context->dtor_cb_count++;
    pthread_mutex_unlock(&context->lock);
    return CL_SUCCESS;
}

/* Command Queue API */

cl_command_queue clCreateCommandQueueWithProperties(cl_context context, cl_device_id device,
                                                    const cl_queue_properties *properties, cl_int *errcode_ret) {
    if (!garnet_cl_valid_context(context)) {
        if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT;
        return NULL;
    }
    if (!garnet_cl_context_has_device(context, device)) {
        if (errcode_ret) *errcode_ret = CL_INVALID_DEVICE;
        return NULL;
    }

    cl_command_queue_properties qprops = 0u;
    size_t prop_count = 0u;
    if (properties) {
        bool seen_props = false;
        size_t i = 0u;
        while (properties[i] != 0u) {
            const cl_queue_properties key = properties[i];
            const cl_queue_properties val = properties[i + 1u];
            if (key == CL_QUEUE_PROPERTIES) {
                if (seen_props) {
                    if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
                    return NULL;
                }
                seen_props = true;
                qprops = (cl_command_queue_properties)val;
            } else {
                if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
                return NULL;
            }
            i += 2u;
            if (i > 32u) {
                if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
                return NULL;
            }
        }
        prop_count = i + 1u;
    }

    const cl_command_queue_properties allowed = CL_QUEUE_OUT_OF_ORDER_EXEC_MODE_ENABLE | CL_QUEUE_PROFILING_ENABLE;
    if ((qprops & ~allowed) != 0u) {
        if (errcode_ret) *errcode_ret = CL_INVALID_QUEUE_PROPERTIES;
        return NULL;
    }

    struct _cl_command_queue *q = (struct _cl_command_queue *)calloc(1u, sizeof(*q));
    if (!q) {
        if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY;
        return NULL;
    }
    if (prop_count > 0u) {
        q->properties_array = (cl_queue_properties *)malloc(prop_count * sizeof(cl_queue_properties));
        if (!q->properties_array) {
            free(q);
            if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY;
            return NULL;
        }
        memcpy(q->properties_array, properties, prop_count * sizeof(cl_queue_properties));
        q->properties_array_count = prop_count;
    }

    q->dispatch = &garnet_cl_icd_dispatch_table;
    q->magic = GARNET_MAGIC_QUEUE;
    atomic_init(&q->refcount, 1u);
    pthread_mutex_init(&q->lock, NULL);
    q->context = context;
    q->device = device;
    q->properties = qprops;
    clRetainContext(context);

    if (errcode_ret) *errcode_ret = CL_SUCCESS;
    return q;
}

cl_command_queue clCreateCommandQueue(cl_context context, cl_device_id device, cl_command_queue_properties properties,
                                      cl_int *errcode_ret) {
    const cl_queue_properties props[] = { CL_QUEUE_PROPERTIES, properties, 0u };
    return clCreateCommandQueueWithProperties(context, device, properties ? props : NULL, errcode_ret);
}

cl_int clRetainCommandQueue(cl_command_queue command_queue) {
    if (!garnet_cl_valid_queue(command_queue)) return CL_INVALID_COMMAND_QUEUE;
    atomic_fetch_add_explicit(&command_queue->refcount, 1u, memory_order_relaxed);
    return CL_SUCCESS;
}

cl_int clReleaseCommandQueue(cl_command_queue command_queue) {
    if (!garnet_cl_valid_queue(command_queue)) return CL_INVALID_COMMAND_QUEUE;
    if (atomic_fetch_sub_explicit(&command_queue->refcount, 1u, memory_order_acq_rel) == 1u) {
        cl_context ctx = command_queue->context;
        pthread_mutex_destroy(&command_queue->lock);
        free(command_queue->properties_array);
        command_queue->magic = 0u;
        free(command_queue);
        clReleaseContext(ctx);
    }
    return CL_SUCCESS;
}

cl_int clGetCommandQueueInfo(cl_command_queue command_queue, cl_command_queue_info param_name, size_t param_value_size,
                             void *param_value, size_t *param_value_size_ret) {
    if (!garnet_cl_valid_queue(command_queue)) return CL_INVALID_COMMAND_QUEUE;
    switch (param_name) {
        case CL_QUEUE_CONTEXT:
            return garnet_cl_copy_info(&command_queue->context, sizeof(command_queue->context), param_value_size,
                                       param_value, param_value_size_ret);
        case CL_QUEUE_DEVICE:
            return garnet_cl_copy_info(&command_queue->device, sizeof(command_queue->device), param_value_size,
                                       param_value, param_value_size_ret);
        case CL_QUEUE_REFERENCE_COUNT: {
            const cl_uint rc = atomic_load_explicit(&command_queue->refcount, memory_order_relaxed);
            return garnet_cl_copy_info(&rc, sizeof(rc), param_value_size, param_value, param_value_size_ret);
        }
        case CL_QUEUE_PROPERTIES:
            return garnet_cl_copy_info(&command_queue->properties, sizeof(command_queue->properties), param_value_size,
                                       param_value, param_value_size_ret);
        case CL_QUEUE_PROPERTIES_ARRAY:
            return garnet_cl_copy_info(command_queue->properties_array,
                                       command_queue->properties_array_count * sizeof(cl_queue_properties),
                                       param_value_size, param_value, param_value_size_ret);
        default:
            return CL_INVALID_VALUE;
    }
}

cl_int clFlush(cl_command_queue command_queue) {
    if (!garnet_cl_valid_queue(command_queue)) return CL_INVALID_COMMAND_QUEUE;
    return CL_SUCCESS;
}

cl_int clFinish(cl_command_queue command_queue) {
    if (!garnet_cl_valid_queue(command_queue)) return CL_INVALID_COMMAND_QUEUE;
    garnet_vk_device *vk = command_queue->device->vk;
    pthread_mutex_lock(&vk->queue_lock);
    const VkResult res = vk->fn.queue_wait_idle(vk->compute_queue);
    pthread_mutex_unlock(&vk->queue_lock);
    return (res == VK_SUCCESS) ? CL_SUCCESS : CL_OUT_OF_RESOURCES;
}

/* Event API */

static void fire_matching_callbacks(cl_event ev, cl_int new_status) {
    garnet_cl_event_cb to_fire[GARNET_CL_MAX_EVENT_CBS];
    uint32_t count = 0u;

    pthread_mutex_lock(&ev->lock);
    for (uint32_t i = 0u; i < ev->cb_count; ++i) {
        if (!ev->cbs[i].fired && (new_status <= ev->cbs[i].status || new_status < 0)) {
            ev->cbs[i].fired = true;
            to_fire[count++] = ev->cbs[i];
        }
    }
    pthread_mutex_unlock(&ev->lock);

    for (uint32_t i = 0u; i < count; ++i) {
        if (to_fire[i].fn) to_fire[i].fn(ev, new_status, to_fire[i].user_data);
    }
}

cl_event garnet_cl_event_create_completed(cl_command_queue queue, cl_command_type cmd_type, cl_ulong queued_ns,
                                          cl_ulong submit_ns, const garnet_vk_dispatch_timestamps *ts) {
    struct _cl_event *ev = (struct _cl_event *)calloc(1u, sizeof(*ev));
    if (!ev) return NULL;
    ev->dispatch = &garnet_cl_icd_dispatch_table;
    ev->magic = GARNET_MAGIC_EVENT;
    atomic_init(&ev->refcount, 1u);
    pthread_mutex_init(&ev->lock, NULL);
    pthread_cond_init(&ev->cond, NULL);
    ev->context = queue->context;
    ev->queue = queue;
    ev->command_type = cmd_type;
    ev->status = CL_COMPLETE;
    ev->profiling_enabled = (queue->properties & CL_QUEUE_PROFILING_ENABLE) != 0u;
    ev->ts_queued = queued_ns;
    ev->ts_submit = submit_ns >= queued_ns ? submit_ns : queued_ns;
    if (ts && ts->valid) {
        ev->ts_start = ts->start_ns;
        ev->ts_end = ts->end_ns >= ts->start_ns ? ts->end_ns : ts->start_ns;
    } else {
        const cl_ulong end_ns = garnet_cl_monotonic_ns();
        ev->ts_start = ev->ts_submit;
        ev->ts_end = end_ns >= ev->ts_start ? end_ns : ev->ts_start;
    }
    clRetainContext(queue->context);
    clRetainCommandQueue(queue);
    return ev;
}

cl_int garnet_cl_wait_event_list(cl_context ctx, cl_uint num_events, const cl_event *event_list) {
    if ((num_events == 0u && event_list != NULL) || (num_events > 0u && event_list == NULL)) {
        return CL_INVALID_EVENT_WAIT_LIST;
    }
    for (cl_uint i = 0u; i < num_events; ++i) {
        if (!garnet_cl_valid_event(event_list[i]) || event_list[i]->context != ctx) {
            return CL_INVALID_EVENT_WAIT_LIST;
        }
    }
    for (cl_uint i = 0u; i < num_events; ++i) {
        cl_event ev = event_list[i];
        pthread_mutex_lock(&ev->lock);
        while (ev->status > CL_COMPLETE) {
            pthread_cond_wait(&ev->cond, &ev->lock);
        }
        const cl_int st = ev->status;
        pthread_mutex_unlock(&ev->lock);
        if (st < 0) return CL_EXEC_STATUS_ERROR_FOR_EVENTS_IN_WAIT_LIST;
    }
    return CL_SUCCESS;
}

cl_int clWaitForEvents(cl_uint num_events, const cl_event *event_list) {
    if (num_events == 0u || !event_list) return CL_INVALID_VALUE;
    if (!garnet_cl_valid_event(event_list[0])) return CL_INVALID_EVENT;
    cl_context ctx = event_list[0]->context;
    for (cl_uint i = 0u; i < num_events; ++i) {
        if (!garnet_cl_valid_event(event_list[i])) return CL_INVALID_EVENT;
        if (event_list[i]->context != ctx) return CL_INVALID_CONTEXT;
    }
    for (cl_uint i = 0u; i < num_events; ++i) {
        cl_event ev = event_list[i];
        pthread_mutex_lock(&ev->lock);
        while (ev->status > CL_COMPLETE) {
            pthread_cond_wait(&ev->cond, &ev->lock);
        }
        const cl_int st = ev->status;
        pthread_mutex_unlock(&ev->lock);
        if (st < 0) return CL_EXEC_STATUS_ERROR_FOR_EVENTS_IN_WAIT_LIST;
    }
    return CL_SUCCESS;
}

cl_event clCreateUserEvent(cl_context context, cl_int *errcode_ret) {
    if (!garnet_cl_valid_context(context)) {
        if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT;
        return NULL;
    }
    struct _cl_event *ev = (struct _cl_event *)calloc(1u, sizeof(*ev));
    if (!ev) {
        if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY;
        return NULL;
    }
    ev->dispatch = &garnet_cl_icd_dispatch_table;
    ev->magic = GARNET_MAGIC_EVENT;
    atomic_init(&ev->refcount, 1u);
    pthread_mutex_init(&ev->lock, NULL);
    pthread_cond_init(&ev->cond, NULL);
    ev->context = context;
    ev->command_type = CL_COMMAND_USER;
    ev->status = CL_SUBMITTED;
    clRetainContext(context);
    if (errcode_ret) *errcode_ret = CL_SUCCESS;
    return ev;
}

cl_int clSetUserEventStatus(cl_event event, cl_int execution_status) {
    if (!garnet_cl_valid_event(event) || event->command_type != CL_COMMAND_USER) return CL_INVALID_EVENT;
    if (execution_status != CL_COMPLETE && execution_status >= 0) return CL_INVALID_VALUE;

    pthread_mutex_lock(&event->lock);
    if (event->status != CL_SUBMITTED) {
        pthread_mutex_unlock(&event->lock);
        return CL_INVALID_OPERATION;
    }
    event->status = execution_status;
    pthread_cond_broadcast(&event->cond);
    pthread_mutex_unlock(&event->lock);

    fire_matching_callbacks(event, execution_status);
    return CL_SUCCESS;
}

cl_int clSetEventCallback(cl_event event, cl_int command_exec_callback_type,
                          void (*pfn_notify)(cl_event, cl_int, void *), void *user_data) {
    if (!garnet_cl_valid_event(event)) return CL_INVALID_EVENT;
    if (!pfn_notify || (command_exec_callback_type != CL_SUBMITTED && command_exec_callback_type != CL_RUNNING &&
                        command_exec_callback_type != CL_COMPLETE)) {
        return CL_INVALID_VALUE;
    }

    bool fire_now = false;
    cl_int cur_status = CL_COMPLETE;
    pthread_mutex_lock(&event->lock);
    cur_status = event->status;
    if (cur_status <= command_exec_callback_type || cur_status < 0) {
        fire_now = true;
    } else {
        if (event->cb_count >= GARNET_CL_MAX_EVENT_CBS) {
            pthread_mutex_unlock(&event->lock);
            return CL_OUT_OF_HOST_MEMORY;
        }
        event->cbs[event->cb_count].status = command_exec_callback_type;
        event->cbs[event->cb_count].fn = pfn_notify;
        event->cbs[event->cb_count].user_data = user_data;
        event->cbs[event->cb_count].fired = false;
        event->cb_count++;
    }
    pthread_mutex_unlock(&event->lock);

    if (fire_now) pfn_notify(event, cur_status, user_data);
    return CL_SUCCESS;
}

cl_int clRetainEvent(cl_event event) {
    if (!garnet_cl_valid_event(event)) return CL_INVALID_EVENT;
    atomic_fetch_add_explicit(&event->refcount, 1u, memory_order_relaxed);
    return CL_SUCCESS;
}

cl_int clReleaseEvent(cl_event event) {
    if (!garnet_cl_valid_event(event)) return CL_INVALID_EVENT;
    if (atomic_fetch_sub_explicit(&event->refcount, 1u, memory_order_acq_rel) == 1u) {
        cl_context ctx = event->context;
        cl_command_queue q = event->queue;
        pthread_cond_destroy(&event->cond);
        pthread_mutex_destroy(&event->lock);
        event->magic = 0u;
        free(event);
        if (q) clReleaseCommandQueue(q);
        clReleaseContext(ctx);
    }
    return CL_SUCCESS;
}

cl_int clGetEventInfo(cl_event event, cl_event_info param_name, size_t param_value_size, void *param_value,
                      size_t *param_value_size_ret) {
    if (!garnet_cl_valid_event(event)) return CL_INVALID_EVENT;
    switch (param_name) {
        case CL_EVENT_COMMAND_QUEUE:
            return garnet_cl_copy_info(&event->queue, sizeof(event->queue), param_value_size, param_value,
                                       param_value_size_ret);
        case CL_EVENT_CONTEXT:
            return garnet_cl_copy_info(&event->context, sizeof(event->context), param_value_size, param_value,
                                       param_value_size_ret);
        case CL_EVENT_COMMAND_TYPE:
            return garnet_cl_copy_info(&event->command_type, sizeof(event->command_type), param_value_size, param_value,
                                       param_value_size_ret);
        case CL_EVENT_COMMAND_EXECUTION_STATUS: {
            pthread_mutex_lock(&event->lock);
            const cl_int st = event->status;
            pthread_mutex_unlock(&event->lock);
            return garnet_cl_copy_info(&st, sizeof(st), param_value_size, param_value, param_value_size_ret);
        }
        case CL_EVENT_REFERENCE_COUNT: {
            const cl_uint rc = atomic_load_explicit(&event->refcount, memory_order_relaxed);
            return garnet_cl_copy_info(&rc, sizeof(rc), param_value_size, param_value, param_value_size_ret);
        }
        default:
            return CL_INVALID_VALUE;
    }
}

cl_int clGetEventProfilingInfo(cl_event event, cl_profiling_info param_name, size_t param_value_size, void *param_value,
                               size_t *param_value_size_ret) {
    if (!garnet_cl_valid_event(event)) return CL_INVALID_EVENT;
    if (!event->profiling_enabled || event->command_type == CL_COMMAND_USER || event->status != CL_COMPLETE) {
        return CL_PROFILING_INFO_NOT_AVAILABLE;
    }
    switch (param_name) {
        case CL_PROFILING_COMMAND_QUEUED:
            return garnet_cl_copy_info(&event->ts_queued, sizeof(event->ts_queued), param_value_size, param_value,
                                       param_value_size_ret);
        case CL_PROFILING_COMMAND_SUBMIT:
            return garnet_cl_copy_info(&event->ts_submit, sizeof(event->ts_submit), param_value_size, param_value,
                                       param_value_size_ret);
        case CL_PROFILING_COMMAND_START:
            return garnet_cl_copy_info(&event->ts_start, sizeof(event->ts_start), param_value_size, param_value,
                                       param_value_size_ret);
        case CL_PROFILING_COMMAND_END:
        case CL_PROFILING_COMMAND_COMPLETE:
            return garnet_cl_copy_info(&event->ts_end, sizeof(event->ts_end), param_value_size, param_value,
                                       param_value_size_ret);
        default:
            return CL_INVALID_VALUE;
    }
}

cl_int clEnqueueMarkerWithWaitList(cl_command_queue command_queue, cl_uint num_events_in_wait_list,
                                   const cl_event *event_wait_list, cl_event *event) {
    if (!garnet_cl_valid_queue(command_queue)) return CL_INVALID_COMMAND_QUEUE;
    const cl_ulong q_ns = garnet_cl_monotonic_ns();
    const cl_int werr = garnet_cl_wait_event_list(command_queue->context, num_events_in_wait_list, event_wait_list);
    if (werr != CL_SUCCESS) return werr;
    if (event) {
        *event = garnet_cl_event_create_completed(command_queue, CL_COMMAND_MARKER, q_ns, garnet_cl_monotonic_ns(),
                                                  NULL);
        if (!*event) return CL_OUT_OF_HOST_MEMORY;
    }
    return CL_SUCCESS;
}

cl_int clEnqueueBarrierWithWaitList(cl_command_queue command_queue, cl_uint num_events_in_wait_list,
                                    const cl_event *event_wait_list, cl_event *event) {
    if (!garnet_cl_valid_queue(command_queue)) return CL_INVALID_COMMAND_QUEUE;
    const cl_ulong q_ns = garnet_cl_monotonic_ns();
    const cl_int werr = garnet_cl_wait_event_list(command_queue->context, num_events_in_wait_list, event_wait_list);
    if (werr != CL_SUCCESS) return werr;
    const cl_int ferr = clFinish(command_queue);
    if (ferr != CL_SUCCESS) return ferr;
    if (event) {
        *event = garnet_cl_event_create_completed(command_queue, CL_COMMAND_BARRIER, q_ns, garnet_cl_monotonic_ns(),
                                                  NULL);
        if (!*event) return CL_OUT_OF_HOST_MEMORY;
    }
    return CL_SUCCESS;
}

/* Sampler API */

static void destroy_vk_samplers(garnet_vk_device *vk, VkSampler sampler, VkSampler normalized) {
    if (normalized != sampler) vk->fn.destroy_sampler(vk->device, normalized, NULL);
    vk->fn.destroy_sampler(vk->device, sampler, NULL);
}

static VkSamplerAddressMode map_cl_address_mode(cl_addressing_mode mode) {
    switch (mode) {
        case CL_ADDRESS_REPEAT:
            return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        case CL_ADDRESS_MIRRORED_REPEAT:
            return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case CL_ADDRESS_CLAMP:
            return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        case CL_ADDRESS_CLAMP_TO_EDGE:
        case CL_ADDRESS_NONE:
        default:
            return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}

cl_sampler clCreateSamplerWithProperties(cl_context context, const cl_sampler_properties *sampler_properties,
                                         cl_int *errcode_ret) {
    if (!garnet_cl_valid_context(context)) {
        if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT;
        return NULL;
    }

    cl_bool normalized = CL_TRUE;
    cl_addressing_mode addr_mode = CL_ADDRESS_CLAMP;
    cl_filter_mode filter_mode = CL_FILTER_NEAREST;
    size_t prop_count = 0u;

    if (sampler_properties) {
        bool seen_norm = false, seen_addr = false, seen_filt = false;
        size_t i = 0u;
        while (sampler_properties[i] != 0u) {
            const cl_sampler_properties key = sampler_properties[i];
            const cl_sampler_properties val = sampler_properties[i + 1u];
            if (key == CL_SAMPLER_NORMALIZED_COORDS) {
                if (seen_norm || (val != CL_FALSE && val != CL_TRUE)) {
                    if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
                    return NULL;
                }
                seen_norm = true;
                normalized = (cl_bool)val;
            } else if (key == CL_SAMPLER_ADDRESSING_MODE) {
                if (seen_addr || (val != CL_ADDRESS_NONE && val != CL_ADDRESS_CLAMP_TO_EDGE &&
                                  val != CL_ADDRESS_CLAMP && val != CL_ADDRESS_REPEAT &&
                                  val != CL_ADDRESS_MIRRORED_REPEAT)) {
                    if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
                    return NULL;
                }
                seen_addr = true;
                addr_mode = (cl_addressing_mode)val;
            } else if (key == CL_SAMPLER_FILTER_MODE) {
                if (seen_filt || (val != CL_FILTER_NEAREST && val != CL_FILTER_LINEAR)) {
                    if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
                    return NULL;
                }
                seen_filt = true;
                filter_mode = (cl_filter_mode)val;
            } else {
                if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
                return NULL;
            }
            i += 2u;
            if (i > 32u) {
                if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
                return NULL;
            }
        }
        prop_count = i + 1u;
    }

    garnet_vk_device *vk = garnet_cl_context_primary_vk(context);
    if (!vk) {
        if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT;
        return NULL;
    }

    VkSamplerCreateInfo sci;
    memset(&sci, 0, sizeof(sci));
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.magFilter = (filter_mode == CL_FILTER_LINEAR) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    sci.minFilter = sci.magFilter;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = map_cl_address_mode(addr_mode);
    sci.addressModeV = sci.addressModeU;
    sci.addressModeW = sci.addressModeU;
    sci.unnormalizedCoordinates = normalized ? VK_FALSE : VK_TRUE;

    VkSampler vk_sampler = VK_NULL_HANDLE;
    if (vk->fn.create_sampler(vk->device, &sci, NULL, &vk_sampler) != VK_SUCCESS) {
        if (errcode_ret) *errcode_ret = CL_OUT_OF_RESOURCES;
        return NULL;
    }

    VkSampler vk_normalized = vk_sampler;
    if (!normalized) {
        sci.unnormalizedCoordinates = VK_FALSE;
        if (vk->fn.create_sampler(vk->device, &sci, NULL, &vk_normalized) != VK_SUCCESS) {
            vk->fn.destroy_sampler(vk->device, vk_sampler, NULL);
            if (errcode_ret) *errcode_ret = CL_OUT_OF_RESOURCES;
            return NULL;
        }
    }

    struct _cl_sampler *s = (struct _cl_sampler *)calloc(1u, sizeof(*s));
    if (!s) {
        destroy_vk_samplers(vk, vk_sampler, vk_normalized);
        if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY;
        return NULL;
    }
    if (prop_count > 0u) {
        s->properties = (cl_sampler_properties *)malloc(prop_count * sizeof(cl_sampler_properties));
        if (!s->properties) {
            destroy_vk_samplers(vk, vk_sampler, vk_normalized);
            free(s);
            if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY;
            return NULL;
        }
        memcpy(s->properties, sampler_properties, prop_count * sizeof(cl_sampler_properties));
        s->property_count = prop_count;
    }

    s->dispatch = &garnet_cl_icd_dispatch_table;
    s->magic = GARNET_MAGIC_SAMPLER;
    atomic_init(&s->refcount, 1u);
    s->context = context;
    s->normalized_coords = normalized;
    s->addressing_mode = addr_mode;
    s->filter_mode = filter_mode;
    s->vk_sampler = vk_sampler;
    s->vk_sampler_normalized = vk_normalized;
    s->spv_mask = (normalized ? GARNET_SPV_SAMPLER_NORMALIZED : 0u) |
                  (filter_mode == CL_FILTER_LINEAR ? GARNET_SPV_SAMPLER_LINEAR : GARNET_SPV_SAMPLER_NEAREST) |
                  (addr_mode == CL_ADDRESS_CLAMP_TO_EDGE     ? GARNET_SPV_SAMPLER_CLAMP_TO_EDGE
                   : addr_mode == CL_ADDRESS_CLAMP           ? GARNET_SPV_SAMPLER_CLAMP
                   : addr_mode == CL_ADDRESS_REPEAT          ? GARNET_SPV_SAMPLER_REPEAT
                   : addr_mode == CL_ADDRESS_MIRRORED_REPEAT ? GARNET_SPV_SAMPLER_MIRRORED_REPEAT
                                                             : 0u);
    clRetainContext(context);

    if (errcode_ret) *errcode_ret = CL_SUCCESS;
    return s;
}

cl_sampler clCreateSampler(cl_context context, cl_bool normalized_coords, cl_addressing_mode addressing_mode,
                           cl_filter_mode filter_mode, cl_int *errcode_ret) {
    const cl_sampler_properties props[] = {
        CL_SAMPLER_NORMALIZED_COORDS, normalized_coords,
        CL_SAMPLER_ADDRESSING_MODE, addressing_mode,
        CL_SAMPLER_FILTER_MODE, filter_mode,
        0u,
    };
    return clCreateSamplerWithProperties(context, props, errcode_ret);
}

cl_int clRetainSampler(cl_sampler sampler) {
    if (!garnet_cl_valid_sampler(sampler)) return CL_INVALID_SAMPLER;
    atomic_fetch_add_explicit(&sampler->refcount, 1u, memory_order_relaxed);
    return CL_SUCCESS;
}

cl_int clReleaseSampler(cl_sampler sampler) {
    if (!garnet_cl_valid_sampler(sampler)) return CL_INVALID_SAMPLER;
    if (atomic_fetch_sub_explicit(&sampler->refcount, 1u, memory_order_acq_rel) == 1u) {
        cl_context ctx = sampler->context;
        garnet_vk_device *vk = garnet_cl_context_primary_vk(ctx);
        if (vk) destroy_vk_samplers(vk, sampler->vk_sampler, sampler->vk_sampler_normalized);
        free(sampler->properties);
        sampler->magic = 0u;
        free(sampler);
        clReleaseContext(ctx);
    }
    return CL_SUCCESS;
}

cl_int clGetSamplerInfo(cl_sampler sampler, cl_sampler_info param_name, size_t param_value_size, void *param_value,
                        size_t *param_value_size_ret) {
    if (!garnet_cl_valid_sampler(sampler)) return CL_INVALID_SAMPLER;
    switch (param_name) {
        case CL_SAMPLER_REFERENCE_COUNT: {
            const cl_uint rc = atomic_load_explicit(&sampler->refcount, memory_order_relaxed);
            return garnet_cl_copy_info(&rc, sizeof(rc), param_value_size, param_value, param_value_size_ret);
        }
        case CL_SAMPLER_CONTEXT:
            return garnet_cl_copy_info(&sampler->context, sizeof(sampler->context), param_value_size, param_value,
                                       param_value_size_ret);
        case CL_SAMPLER_NORMALIZED_COORDS:
            return garnet_cl_copy_info(&sampler->normalized_coords, sizeof(sampler->normalized_coords),
                                       param_value_size, param_value, param_value_size_ret);
        case CL_SAMPLER_ADDRESSING_MODE:
            return garnet_cl_copy_info(&sampler->addressing_mode, sizeof(sampler->addressing_mode), param_value_size,
                                       param_value, param_value_size_ret);
        case CL_SAMPLER_FILTER_MODE:
            return garnet_cl_copy_info(&sampler->filter_mode, sizeof(sampler->filter_mode), param_value_size,
                                       param_value, param_value_size_ret);
        case CL_SAMPLER_PROPERTIES:
            return garnet_cl_copy_info(sampler->properties, sampler->property_count * sizeof(cl_sampler_properties),
                                       param_value_size, param_value, param_value_size_ret);
        default:
            return CL_INVALID_VALUE;
    }
}
