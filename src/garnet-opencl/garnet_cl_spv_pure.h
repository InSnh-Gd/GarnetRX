#ifndef GARNET_CL_SPV_PURE_H
#define GARNET_CL_SPV_PURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Pure-C SPIR-V compute module validator and descriptor/push-constant reflector. */

#define GARNET_SPV_MAGIC 0x07230203u
#define GARNET_SPV_MAX_KERNELS 64u
#define GARNET_SPV_MAX_ARGS 64u
#define GARNET_SPV_MAX_SPEC_CONSTANTS 64u
#define GARNET_SPV_MAX_NAME 128u
#define GARNET_SPV_MAX_BOUND 1048576u
#define GARNET_SPV_MAX_CAPABILITIES 64u
#define GARNET_SPV_MAX_LITERAL_SAMPLERS 16u /* every Vulkan device binds at least this many */
#define GARNET_SPV_MAX_SETS 4u /* every Vulkan device binds at least this many */
#define GARNET_SPV_MAX_POD_BYTES 1024u /* CL_DEVICE_MAX_PARAMETER_SIZE: a struct can be passed by value */

/* SPIR-V opcodes used for compute reflection */
#define GARNET_SPV_OP_ENTRY_POINT 15u
#define GARNET_SPV_OP_EXECUTION_MODE 16u
#define GARNET_SPV_OP_TYPE_VOID 19u
#define GARNET_SPV_OP_TYPE_BOOL 20u
#define GARNET_SPV_OP_TYPE_INT 21u
#define GARNET_SPV_OP_TYPE_FLOAT 22u
#define GARNET_SPV_OP_TYPE_VECTOR 23u
#define GARNET_SPV_OP_TYPE_MATRIX 24u
#define GARNET_SPV_OP_TYPE_IMAGE 25u
#define GARNET_SPV_OP_TYPE_SAMPLER 26u
#define GARNET_SPV_OP_TYPE_SAMPLED_IMAGE 27u
#define GARNET_SPV_OP_TYPE_ARRAY 28u
#define GARNET_SPV_OP_TYPE_RUNTIME_ARRAY 29u
#define GARNET_SPV_OP_TYPE_STRUCT 30u
#define GARNET_SPV_OP_TYPE_POINTER 32u
#define GARNET_SPV_OP_EXT_INST_IMPORT 11u
#define GARNET_SPV_OP_EXT_INST 12u
#define GARNET_SPV_OP_CONSTANT 43u
#define GARNET_SPV_OP_CONSTANT_COMPOSITE 44u
#define GARNET_SPV_OP_SPEC_CONSTANT_COMPOSITE 51u
#define GARNET_SPV_OP_SPEC_CONSTANT_TRUE 48u
#define GARNET_SPV_OP_SPEC_CONSTANT_FALSE 49u
#define GARNET_SPV_OP_SPEC_CONSTANT 50u
#define GARNET_SPV_OP_VARIABLE 59u
#define GARNET_SPV_OP_DECORATE 71u
#define GARNET_SPV_OP_MEMBER_DECORATE 72u
#define GARNET_SPV_OP_NAME 5u
#define GARNET_SPV_OP_STRING 7u
#define GARNET_SPV_OP_CAPABILITY 17u
#define GARNET_SPV_OP_MEMBER_NAME 6u

/* SPIR-V execution models & modes */
#define GARNET_SPV_EXEC_MODEL_GL_COMPUTE 5u
#define GARNET_SPV_EXEC_MODEL_KERNEL 6u
#define GARNET_SPV_EXEC_MODE_LOCAL_SIZE 17u
#define GARNET_SPV_EXEC_MODE_LOCAL_SIZE_ID 38u

/* SPIR-V storage classes */
#define GARNET_SPV_STORAGE_UNIFORM_CONSTANT 0u
#define GARNET_SPV_STORAGE_UNIFORM 2u
#define GARNET_SPV_STORAGE_WORKGROUP 4u
#define GARNET_SPV_STORAGE_PUSH_CONSTANT 9u
#define GARNET_SPV_STORAGE_STORAGE_BUFFER 12u

/* SPIR-V decorations */
#define GARNET_SPV_DEC_SPEC_ID 1u
#define GARNET_SPV_DEC_BLOCK 2u
#define GARNET_SPV_DEC_BUFFER_BLOCK 3u
#define GARNET_SPV_DEC_BUILTIN 11u
#define GARNET_SPV_BUILTIN_NUM_WORKGROUPS 24u
#define GARNET_SPV_BUILTIN_WORKGROUP_SIZE 25u
#define GARNET_SPV_BUILTIN_WORKGROUP_ID 26u
#define GARNET_SPV_BUILTIN_GLOBAL_INVOCATION_ID 28u

/* NonSemantic.ClspvReflection instructions */
#define GARNET_SPV_REFL_KERNEL 1u
#define GARNET_SPV_REFL_ARG_INFO 2u
#define GARNET_SPV_REFL_ARG_STORAGE_BUFFER 3u
#define GARNET_SPV_REFL_ARG_UNIFORM 4u
#define GARNET_SPV_REFL_ARG_POD_STORAGE_BUFFER 5u
#define GARNET_SPV_REFL_ARG_POD_UNIFORM 6u
#define GARNET_SPV_REFL_ARG_POD_PUSH_CONSTANT 7u
#define GARNET_SPV_REFL_ARG_SAMPLED_IMAGE 8u
#define GARNET_SPV_REFL_ARG_STORAGE_IMAGE 9u
#define GARNET_SPV_REFL_ARG_SAMPLER 10u
#define GARNET_SPV_REFL_ARG_WORKGROUP 11u
#define GARNET_SPV_REFL_SPEC_WG_SIZE 12u
#define GARNET_SPV_REFL_LITERAL_SAMPLER 23u
#define GARNET_SPV_REFL_REQUIRED_WG_SIZE 24u
#define GARNET_SPV_REFL_SAMPLER_MASK 41u /* NormalizedSamplerMaskPushConstant */
#define GARNET_SPV_REFL_WORKGROUP_VARIABLE_SIZE 42u
/* sampler mask bits, as in clspv's include/clspv/Sampler.h */
#define GARNET_SPV_SAMPLER_NORMALIZED 0x01u
#define GARNET_SPV_SAMPLER_ADDRESS_MASK 0x0Eu
#define GARNET_SPV_SAMPLER_CLAMP_TO_EDGE 0x02u
#define GARNET_SPV_SAMPLER_CLAMP 0x04u
#define GARNET_SPV_SAMPLER_REPEAT 0x06u
#define GARNET_SPV_SAMPLER_MIRRORED_REPEAT 0x08u
#define GARNET_SPV_SAMPLER_FILTER_MASK 0x30u
#define GARNET_SPV_SAMPLER_NEAREST 0x10u
#define GARNET_SPV_SAMPLER_LINEAR 0x20u
/* ... and the ones that ask the runtime for NDRange values */
#define GARNET_SPV_REFL_SPEC_GLOBAL_OFFSET 13u
#define GARNET_SPV_REFL_SPEC_WORK_DIM 14u
#define GARNET_SPV_REFL_PUSH_FIRST 15u /* 15..20, in garnet_spv_ndrange_push order */
#define GARNET_SPV_DEC_BINDING 33u
#define GARNET_SPV_DEC_DESCRIPTOR_SET 34u
#define GARNET_SPV_DEC_OFFSET 35u

typedef enum garnet_spv_status {
    GARNET_SPV_OK = 0,
    GARNET_SPV_ERR_NULL_INPUT = -1,
    GARNET_SPV_ERR_TRUNCATED = -2,
    GARNET_SPV_ERR_BAD_ALIGNMENT = -3,
    GARNET_SPV_ERR_BAD_MAGIC = -4,
    GARNET_SPV_ERR_BAD_BOUND = -5,
    GARNET_SPV_ERR_BAD_WORD_COUNT = -6,
    GARNET_SPV_ERR_BAD_STRING = -7,
    GARNET_SPV_ERR_INVALID_ID = -8,
    GARNET_SPV_ERR_NO_ENTRY_POINT = -9,
    GARNET_SPV_ERR_TOO_MANY_KERNELS = -10,
    GARNET_SPV_ERR_TOO_MANY_ARGS = -11,
    GARNET_SPV_ERR_DUPLICATE_BINDING = -12,
    GARNET_SPV_ERR_OVERFLOW = -13,
    GARNET_SPV_ERR_OUT_OF_MEMORY = -14,
    GARNET_SPV_ERR_UNSUPPORTED = -15 /* reject_reason says what */
} garnet_spv_status;

typedef enum garnet_spv_arg_kind {
    GARNET_SPV_ARG_BUFFER = 0,
    GARNET_SPV_ARG_UNIFORM_BUFFER = 1,
    GARNET_SPV_ARG_IMAGE = 2,
    GARNET_SPV_ARG_SAMPLER = 3,
    GARNET_SPV_ARG_SCALAR = 4,
    GARNET_SPV_ARG_LOCAL_MEM = 5,
    GARNET_SPV_ARG_UNUSED = 6 /* the compiler dropped it: it takes a value nothing reads */
} garnet_spv_arg_kind;

/* Where a GARNET_SPV_ARG_SCALAR value lives; push_offset is its offset there. */
typedef enum garnet_spv_pod {
    GARNET_SPV_POD_PUSH = 0,
    GARNET_SPV_POD_STORAGE = 1,
    GARNET_SPV_POD_UNIFORM = 2
} garnet_spv_pod;

typedef struct garnet_spv_arg {
    garnet_spv_arg_kind kind;
    uint32_t descriptor_set;
    uint32_t binding;
    uint32_t push_offset;
    uint32_t size_bytes;
    uint32_t spec_id;
    bool has_spec_id;
    garnet_spv_pod pod;
    bool sampled; /* an image the module reads through a sampled-image descriptor */
    /* A sampler that reads a 3D image: Vulkan allows unnormalized coordinates only on 1D and 2D
     * images, so the kernel converts them itself. It reads the sampler's mask at this push
     * constant offset and expects a sampler with normalized coordinates. */
    bool wants_sampler_mask;
    uint32_t sampler_mask_offset;
    uint32_t elem_bytes; /* __local pointer: element size, to turn an argument size into an array length */
    char name[GARNET_SPV_MAX_NAME];
} garnet_spv_arg;

typedef struct garnet_spv_spec_const {
    uint32_t id;
    uint32_t spec_id;
    uint32_t size_bytes;
    uint32_t default_value;
} garnet_spv_spec_const;

typedef enum garnet_spv_ndrange_push {
    GARNET_SPV_PUSH_GLOBAL_OFFSET = 0,
    GARNET_SPV_PUSH_ENQUEUED_LOCAL_SIZE = 1,
    GARNET_SPV_PUSH_GLOBAL_SIZE = 2,
    GARNET_SPV_PUSH_REGION_OFFSET = 3,
    GARNET_SPV_PUSH_NUM_WORKGROUPS = 4,
    GARNET_SPV_PUSH_REGION_GROUP_OFFSET = 5,
    GARNET_SPV_PUSH_COUNT = 6
} garnet_spv_ndrange_push;

/* Where the module expects the NDRange values it cannot read from Vulkan built-ins. */
typedef struct garnet_spv_ndrange {
    bool uses_global_id;
    bool uses_workgroup_id;
    bool uses_num_workgroups;
    bool has_spec_global_offset;
    uint32_t spec_global_offset[3];
    bool has_spec_work_dim;
    uint32_t spec_work_dim;
    struct {
        uint32_t offset;
        uint32_t size; /* three 32-bit or 64-bit values; 0 when not requested */
    } push[GARNET_SPV_PUSH_COUNT];
} garnet_spv_ndrange;

/* Writes the three values a module asked for, at the width it declared. */
static inline void garnet_spv_put_ndrange(const garnet_spv_ndrange *nd, garnet_spv_ndrange_push which,
                                          const size_t value[3], uint8_t *push) {
    const uint32_t size = nd->push[which].size;
    for (uint32_t d = 0u; d < 3u && size != 0u; ++d) {
        const uint64_t wide = value[d];
        const uint32_t narrow = (uint32_t)value[d];
        const size_t width = size / 3u;
        memcpy(push + nd->push[which].offset + d * width,
               width == sizeof(wide) ? (const void *)&wide : (const void *)&narrow, width);
    }
}

/* A sampler declared in the source: the runtime creates it and binds it for every kernel. */
typedef struct garnet_spv_literal_sampler {
    uint32_t descriptor_set;
    uint32_t binding;
    uint32_t mask;
} garnet_spv_literal_sampler;

typedef struct garnet_spv_kernel {
    uint32_t entry_id;
    uint32_t exec_model;
    char name[GARNET_SPV_MAX_NAME];
    /* From the WorkgroupSize built-in if the module has one (it overrides LocalSize). Where
     * local_is_spec is set, local_size is only the default and the dispatch supplies the size. */
    uint32_t local_size[3];
    bool has_local_size;
    bool local_is_spec[3];
    uint32_t local_spec_id[3];
    bool has_reqd_size; /* reqd_work_group_size, from reflection */
    uint32_t reqd_size[3];
    uint32_t arg_count;
    garnet_spv_arg args[GARNET_SPV_MAX_ARGS];
    uint32_t push_constant_size;
    uint32_t descriptor_count;
    uint32_t max_descriptor_set;
    uint32_t static_local_bytes; /* __local arrays declared inside kernels of this module */
    garnet_spv_ndrange ndrange;
} garnet_spv_kernel;

typedef struct garnet_spv_module {
    uint32_t version_major;
    uint32_t version_minor;
    uint32_t bound;
    bool reflected; /* argument tables come from NonSemantic.ClspvReflection */
    char reject_reason[192];
    uint32_t capability_count;
    uint32_t capabilities[GARNET_SPV_MAX_CAPABILITIES];
    uint32_t literal_sampler_count;
    garnet_spv_literal_sampler literal_samplers[GARNET_SPV_MAX_LITERAL_SAMPLERS];
    uint32_t kernel_count;
    garnet_spv_kernel kernels[GARNET_SPV_MAX_KERNELS];
    uint32_t spec_const_count;
    garnet_spv_spec_const spec_consts[GARNET_SPV_MAX_SPEC_CONSTANTS];
} garnet_spv_module;

typedef struct garnet_spv_type_info {
    uint32_t opcode;
    uint32_t elem_type_id;
    uint32_t width_bits;
    uint32_t count;
    uint32_t storage_class;
    uint32_t member_count;
    uint32_t member_types[GARNET_SPV_MAX_ARGS];
    uint32_t member_offsets[GARNET_SPV_MAX_ARGS];
    bool member_has_offset[GARNET_SPV_MAX_ARGS];
    bool is_buffer_block;
} garnet_spv_type_info;

typedef struct garnet_spv_var_info {
    bool present;
    uint32_t type_id;
    uint32_t storage_class;
    bool has_set;
    uint32_t descriptor_set;
    bool has_binding;
    uint32_t binding;
    bool has_spec_id;
    uint32_t spec_id;
    char name[GARNET_SPV_MAX_NAME];
} garnet_spv_var_info;

typedef struct garnet_spv_member_name {
    uint32_t struct_id;
    uint32_t member_index;
    char name[GARNET_SPV_MAX_NAME];
} garnet_spv_member_name;

static inline uint32_t garnet_spv_read_u32(const uint8_t *bytes, size_t word_index) {
    const uint8_t *p = bytes + word_index * 4u;
    return ((uint32_t)p[0]) | ((uint32_t)p[1] << 8u) | ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
}

static inline bool garnet_spv_read_string(const uint8_t *bytes, size_t start_word, size_t end_word,
                                          char *out, size_t out_cap, size_t *words_consumed) {
    if (start_word >= end_word || !out || out_cap == 0u) return false;
    size_t out_len = 0u;
    for (size_t w = start_word; w < end_word; ++w) {
        const uint32_t word = garnet_spv_read_u32(bytes, w);
        for (unsigned b = 0u; b < 4u; ++b) {
            const char c = (char)((word >> (b * 8u)) & 0xFFu);
            if (c == '\0') {
                out[out_len] = '\0';
                if (words_consumed) *words_consumed = (w - start_word) + 1u;
                return out_len > 0u;
            }
            if (out_len + 1u >= out_cap) return false;
            out[out_len++] = c;
        }
    }
    return false;
}

static inline uint32_t garnet_spv_type_size_bytes(const garnet_spv_type_info *types, uint32_t bound,
                                                  uint32_t type_id, unsigned depth) {
    if (depth > 16u || type_id == 0u || type_id >= bound) return 0u;
    const garnet_spv_type_info *t = &types[type_id];
    switch (t->opcode) {
        case GARNET_SPV_OP_TYPE_BOOL:
            return 4u;
        case GARNET_SPV_OP_TYPE_INT:
        case GARNET_SPV_OP_TYPE_FLOAT:
            if (t->width_bits == 0u || (t->width_bits % 8u) != 0u) return 0u;
            return t->width_bits / 8u;
        case GARNET_SPV_OP_TYPE_VECTOR: {
            const uint32_t elem = garnet_spv_type_size_bytes(types, bound, t->elem_type_id, depth + 1u);
            if (elem == 0u || t->count == 0u || t->count > 16u) return 0u;
            return elem * t->count;
        }
        case GARNET_SPV_OP_TYPE_MATRIX: {
            const uint32_t col = garnet_spv_type_size_bytes(types, bound, t->elem_type_id, depth + 1u);
            if (col == 0u || t->count == 0u || t->count > 16u) return 0u;
            return col * t->count;
        }
        case GARNET_SPV_OP_TYPE_STRUCT: {
            uint32_t total = 0u;
            for (uint32_t i = 0u; i < t->member_count; ++i) {
                const uint32_t msz = garnet_spv_type_size_bytes(types, bound, t->member_types[i], depth + 1u);
                if (msz == 0u) continue;
                const uint32_t off = t->member_has_offset[i] ? t->member_offsets[i] : total;
                if (off > UINT32_MAX - msz) return 0u;
                if (off + msz > total) total = off + msz;
            }
            return total;
        }
        default:
            return 0u;
    }
}

static inline bool garnet_spv_arg_uses_descriptor(const garnet_spv_arg *a) {
    if (a->kind == GARNET_SPV_ARG_SCALAR) return a->pod != GARNET_SPV_POD_PUSH;
    return a->kind != GARNET_SPV_ARG_LOCAL_MEM && a->kind != GARNET_SPV_ARG_UNUSED;
}

static inline int garnet_spv_arg_compare(const garnet_spv_arg *a, const garnet_spv_arg *b) {
    const int a_cat = (a->kind == GARNET_SPV_ARG_SCALAR) ? 1 : ((a->kind == GARNET_SPV_ARG_LOCAL_MEM) ? 2 : 0);
    const int b_cat = (b->kind == GARNET_SPV_ARG_SCALAR) ? 1 : ((b->kind == GARNET_SPV_ARG_LOCAL_MEM) ? 2 : 0);
    if (a_cat != b_cat) return a_cat - b_cat;
    if (a_cat == 0) {
        if (a->descriptor_set != b->descriptor_set) return (a->descriptor_set < b->descriptor_set) ? -1 : 1;
        if (a->binding != b->binding) return (a->binding < b->binding) ? -1 : 1;
        return 0;
    }
    if (a_cat == 1) {
        if (a->push_offset != b->push_offset) return (a->push_offset < b->push_offset) ? -1 : 1;
        return 0;
    }
    if (a->has_spec_id != b->has_spec_id) return a->has_spec_id ? -1 : 1;
    if (a->spec_id != b->spec_id) return (a->spec_id < b->spec_id) ? -1 : 1;
    return 0;
}

/* NonSemantic.ClspvReflection: instruction numbers and operand order as in SPIRV-Headers
 * NonSemanticClspvReflection.h and clspv's SPIRVProducerPass.cpp. */
static inline const char *garnet_spv_refl_name(uint32_t what) {
    static const char *const names[] = {
        "?", "Kernel", "ArgumentInfo", "ArgumentStorageBuffer", "ArgumentUniform", "ArgumentPodStorageBuffer",
        "ArgumentPodUniform", "ArgumentPodPushConstant", "ArgumentSampledImage", "ArgumentStorageImage",
        "ArgumentSampler", "ArgumentWorkgroup", "SpecConstantWorkgroupSize", "SpecConstantGlobalOffset",
        "SpecConstantWorkDim", "PushConstantGlobalOffset", "PushConstantEnqueuedLocalSize", "PushConstantGlobalSize",
        "PushConstantRegionOffset", "PushConstantNumWorkgroups", "PushConstantRegionGroupOffset",
        "ConstantDataStorageBuffer", "ConstantDataUniform", "LiteralSampler", "PropertyRequiredWorkgroupSize",
        "SpecConstantSubgroupMaxSize", "ArgumentPointerPushConstant", "ArgumentPointerUniform",
        "ProgramScopeVariablesStorageBuffer", "ProgramScopeVariablePointerRelocation",
        "ImageArgumentInfoChannelOrderPushConstant", "ImageArgumentInfoChannelDataTypePushConstant",
        "ImageArgumentInfoChannelOrderUniform", "ImageArgumentInfoChannelDataTypeUniform",
        "ArgumentStorageTexelBuffer", "ArgumentUniformTexelBuffer", "ConstantDataPointerPushConstant",
        "ProgramScopeVariablePointerPushConstant", "PrintfInfo", "PrintfBufferStorageBuffer",
        "PrintfBufferPointerPushConstant", "NormalizedSamplerMaskPushConstant", "WorkgroupVariableSize",
    };
    return what < sizeof(names) / sizeof(names[0]) ? names[what] : "?";
}

/* Refuses a module the runtime would otherwise run wrongly; the reason goes into the build log. */
static inline garnet_spv_status garnet_spv_refuse(garnet_spv_module *out, const char *what, const char *detail) {
    snprintf(out->reject_reason, sizeof(out->reject_reason), "%s%s%s", what, detail[0] ? ": " : "", detail);
    return GARNET_SPV_ERR_UNSUPPORTED;
}

/* One Argument* instruction. `value` holds its operands after the kernel declaration. */
static inline garnet_spv_status garnet_spv_reflect_arg(garnet_spv_module *out, garnet_spv_kernel *k, uint32_t what,
                                                       const uint32_t *value) {
    const uint32_t ordinal = value[0];
    if (ordinal >= k->arg_count || k->args[ordinal].kind != GARNET_SPV_ARG_UNUSED) return GARNET_SPV_ERR_INVALID_ID;
    garnet_spv_arg *a = &k->args[ordinal];
    a->size_bytes = (uint32_t)sizeof(void *);
    bool has_binding = true;
    switch (what) {
        case GARNET_SPV_REFL_ARG_STORAGE_BUFFER:
            a->kind = GARNET_SPV_ARG_BUFFER;
            break;
        case GARNET_SPV_REFL_ARG_UNIFORM:
            a->kind = GARNET_SPV_ARG_UNIFORM_BUFFER;
            break;
        case GARNET_SPV_REFL_ARG_SAMPLED_IMAGE:
        case GARNET_SPV_REFL_ARG_STORAGE_IMAGE:
            a->kind = GARNET_SPV_ARG_IMAGE;
            a->sampled = what == GARNET_SPV_REFL_ARG_SAMPLED_IMAGE;
            break;
        case GARNET_SPV_REFL_ARG_SAMPLER:
            a->kind = GARNET_SPV_ARG_SAMPLER;
            break;
        case GARNET_SPV_REFL_ARG_POD_STORAGE_BUFFER:
        case GARNET_SPV_REFL_ARG_POD_UNIFORM:
        case GARNET_SPV_REFL_ARG_POD_PUSH_CONSTANT: {
            has_binding = what != GARNET_SPV_REFL_ARG_POD_PUSH_CONSTANT;
            const uint32_t offset = value[has_binding ? 3 : 1];
            const uint32_t size = value[has_binding ? 4 : 2];
            const uint32_t limit = has_binding ? 65536u : 256u;
            if (size == 0u || size > GARNET_SPV_MAX_POD_BYTES || offset > limit - size) {
                return garnet_spv_refuse(out, "unsupported plain argument size or offset in kernel", k->name);
            }
            a->kind = GARNET_SPV_ARG_SCALAR;
            a->pod = !has_binding ? GARNET_SPV_POD_PUSH
                     : what == GARNET_SPV_REFL_ARG_POD_UNIFORM ? GARNET_SPV_POD_UNIFORM
                                                                : GARNET_SPV_POD_STORAGE;
            a->push_offset = offset;
            a->size_bytes = size;
            break;
        }
        case GARNET_SPV_REFL_ARG_WORKGROUP:
            has_binding = false;
            if (value[2] == 0u) return GARNET_SPV_ERR_INVALID_ID;
            a->kind = GARNET_SPV_ARG_LOCAL_MEM;
            a->has_spec_id = true;
            a->spec_id = value[1];
            a->elem_bytes = value[2];
            a->size_bytes = value[2];
            break;
        default:
            return GARNET_SPV_ERR_INVALID_ID;
    }
    if (has_binding) {
        if (value[1] >= GARNET_SPV_MAX_SETS) {
            return garnet_spv_refuse(out, "descriptor set number too high in kernel", k->name);
        }
        a->descriptor_set = value[1];
        a->binding = value[2];
    }
    return GARNET_SPV_OK;
}

/* Arguments may share a descriptor only when they are plain values packed into one buffer. */
static inline garnet_spv_status garnet_spv_count_descriptors(garnet_spv_module *out, garnet_spv_kernel *k) {
    for (uint32_t i = 0u; i < out->literal_sampler_count; ++i) {
        const garnet_spv_literal_sampler *s = &out->literal_samplers[i];
        for (uint32_t j = 0u; j < k->arg_count; ++j) {
            const garnet_spv_arg *a = &k->args[j];
            if (garnet_spv_arg_uses_descriptor(a) && a->descriptor_set == s->descriptor_set &&
                a->binding == s->binding) {
                return garnet_spv_refuse(out, "literal sampler shares a binding with an argument of kernel", k->name);
            }
        }
        k->descriptor_count++;
        if (s->descriptor_set > k->max_descriptor_set) k->max_descriptor_set = s->descriptor_set;
    }
    for (uint32_t i = 0u; i < k->arg_count; ++i) {
        const garnet_spv_arg *a = &k->args[i];
        if (!garnet_spv_arg_uses_descriptor(a)) continue;
        bool shared = false;
        for (uint32_t j = 0u; j < i; ++j) {
            const garnet_spv_arg *b = &k->args[j];
            if (!garnet_spv_arg_uses_descriptor(b) || b->descriptor_set != a->descriptor_set ||
                b->binding != a->binding) {
                continue;
            }
            if (a->kind != GARNET_SPV_ARG_SCALAR || b->kind != GARNET_SPV_ARG_SCALAR || a->pod != b->pod) {
                return GARNET_SPV_ERR_DUPLICATE_BINDING;
            }
            shared = true;
        }
        if (shared) continue;
        k->descriptor_count++;
        if (a->descriptor_set > k->max_descriptor_set) k->max_descriptor_set = a->descriptor_set;
    }
    /* a dispatch writes them all in one call */
    if (k->descriptor_count > GARNET_SPV_MAX_ARGS) {
        return garnet_spv_refuse(out, "too many descriptors in kernel", k->name);
    }
    return GARNET_SPV_OK;
}

/* NULL if Vulkan can express the sampler, else why not. */
static inline const char *garnet_spv_sampler_problem(uint32_t mask) {
    if (mask & ~(GARNET_SPV_SAMPLER_NORMALIZED | GARNET_SPV_SAMPLER_ADDRESS_MASK | GARNET_SPV_SAMPLER_FILTER_MASK)) {
        return "unknown bits";
    }
    const uint32_t address = mask & GARNET_SPV_SAMPLER_ADDRESS_MASK;
    const uint32_t filter = mask & GARNET_SPV_SAMPLER_FILTER_MASK;
    if (address > GARNET_SPV_SAMPLER_MIRRORED_REPEAT) return "unknown addressing mode";
    if (filter != GARNET_SPV_SAMPLER_NEAREST && filter != GARNET_SPV_SAMPLER_LINEAR) return "unknown filter mode";
    if (!(mask & GARNET_SPV_SAMPLER_NORMALIZED) &&
        (address == GARNET_SPV_SAMPLER_REPEAT || address == GARNET_SPV_SAMPLER_MIRRORED_REPEAT)) {
        return "unnormalized coordinates cannot repeat";
    }
    return NULL;
}

/* Builds each kernel's argument list from the module's reflection. A module without Kernel
 * instructions leaves `reflected` false and keeps the table synthesised from its variables. */
static inline garnet_spv_status garnet_spv_reflect(const uint8_t *bytes, size_t word_count, uint32_t bound,
                                                   uint32_t reflection_id, const uint32_t *const_u32,
                                                   const bool *has_const_u32, garnet_spv_module *out) {
    /* For an OpString its word position, for an ArgumentInfo that of its name string. */
    size_t *string_at = (size_t *)calloc(bound, sizeof(*string_at));
    uint8_t *kernel_of = (uint8_t *)calloc(bound, sizeof(*kernel_of)); /* Kernel result -> index + 1 */
    if (!string_at || !kernel_of) {
        free(string_at);
        free(kernel_of);
        return GARNET_SPV_ERR_OUT_OF_MEMORY;
    }
    bool described[GARNET_SPV_MAX_KERNELS] = { false };
    bool wants_kernel = false;
    garnet_spv_status status = GARNET_SPV_OK;

    for (size_t pos = 5u; pos < word_count && status == GARNET_SPV_OK;) {
        const uint32_t inst = garnet_spv_read_u32(bytes, pos);
        const uint32_t wc = inst >> 16u;
        const size_t at = pos;
        pos += wc;
        if ((inst & 0xFFFFu) == GARNET_SPV_OP_STRING && wc >= 3u) {
            const uint32_t id = garnet_spv_read_u32(bytes, at + 1u);
            if (id < bound) string_at[id] = at;
            continue;
        }
        if ((inst & 0xFFFFu) != GARNET_SPV_OP_EXT_INST || wc < 5u ||
            garnet_spv_read_u32(bytes, at + 3u) != reflection_id) {
            continue;
        }
        const uint32_t result = garnet_spv_read_u32(bytes, at + 2u);
        const uint32_t what = garnet_spv_read_u32(bytes, at + 4u);
        const uint32_t operands = wc - 5u;
        uint32_t id[7] = { 0u };
        for (uint32_t i = 0u; i < operands && i < 7u; ++i) id[i] = garnet_spv_read_u32(bytes, at + 5u + i);
        if (result >= bound) {
            status = GARNET_SPV_ERR_INVALID_ID;
        } else if (what == GARNET_SPV_REFL_KERNEL) {
            if (operands < 3u) {
                status = garnet_spv_refuse(out, "reflection without an argument count (compiler too old)", "");
                break;
            }
            uint32_t k = 0u;
            while (k < out->kernel_count && out->kernels[k].entry_id != id[0]) k++;
            if (k == out->kernel_count || described[k] || id[2] >= bound || !has_const_u32[id[2]]) {
                status = GARNET_SPV_ERR_INVALID_ID;
                break;
            }
            if (const_u32[id[2]] > GARNET_SPV_MAX_ARGS) {
                status = garnet_spv_refuse(out, "too many arguments in kernel", out->kernels[k].name);
                break;
            }
            if (operands >= 4u && id[3] < bound && (const_u32[id[3]] & 1u) != 0u) {
                status = garnet_spv_refuse(out, "printf is not supported, used by kernel", out->kernels[k].name);
                break;
            }
            described[k] = true;
            out->reflected = true;
            kernel_of[result] = (uint8_t)(k + 1u);
            out->kernels[k].arg_count = const_u32[id[2]];
            for (uint32_t i = 0u; i < GARNET_SPV_MAX_ARGS; ++i) out->kernels[k].args[i].kind = GARNET_SPV_ARG_UNUSED;
        } else if (what == GARNET_SPV_REFL_ARG_INFO) {
            if (operands >= 1u && id[0] < bound) string_at[result] = string_at[id[0]];
        } else if ((what >= GARNET_SPV_REFL_ARG_STORAGE_BUFFER && what <= GARNET_SPV_REFL_ARG_WORKGROUP) ||
                   what == GARNET_SPV_REFL_REQUIRED_WG_SIZE || what == GARNET_SPV_REFL_SAMPLER_MASK) {
            wants_kernel = true;
            /* operands after the kernel declaration; an ArgumentInfo may follow them */
            uint32_t need = 3u; /* ordinal, set, binding; or ordinal, offset, size */
            if (what == GARNET_SPV_REFL_ARG_POD_STORAGE_BUFFER || what == GARNET_SPV_REFL_ARG_POD_UNIFORM) need = 5u;
            if (operands < need + 1u) {
                status = GARNET_SPV_ERR_BAD_WORD_COUNT;
                break;
            }
            const uint32_t k = id[0] < bound ? kernel_of[id[0]] : 0u;
            if (k == 0u) {
                status = GARNET_SPV_ERR_INVALID_ID;
                break;
            }
            uint32_t value[5] = { 0u };
            for (uint32_t i = 0u; i < need && status == GARNET_SPV_OK; ++i) {
                if (id[i + 1u] >= bound || !has_const_u32[id[i + 1u]]) status = GARNET_SPV_ERR_INVALID_ID;
                else value[i] = const_u32[id[i + 1u]];
            }
            if (status != GARNET_SPV_OK) break;
            garnet_spv_kernel *kernel = &out->kernels[k - 1u];
            if (what == GARNET_SPV_REFL_REQUIRED_WG_SIZE) {
                for (uint32_t d = 0u; d < 3u; ++d) {
                    if (value[d] == 0u || !kernel->has_local_size ||
                        (!kernel->local_is_spec[d] && kernel->local_size[d] != value[d])) {
                        status = garnet_spv_refuse(out, "required work-group size contradicts the module in kernel",
                                                   kernel->name);
                        break;
                    }
                    kernel->reqd_size[d] = value[d];
                }
                kernel->has_reqd_size = status == GARNET_SPV_OK;
                continue;
            }
            if (what == GARNET_SPV_REFL_SAMPLER_MASK) { /* ordinal, offset, size; after its ArgumentSampler */
                if (value[0] >= kernel->arg_count || kernel->args[value[0]].kind != GARNET_SPV_ARG_SAMPLER ||
                    value[2] != 4u || (value[1] & 3u) != 0u || value[1] > 252u) {
                    status = garnet_spv_refuse(out, "unusable sampler mask in kernel", kernel->name);
                    break;
                }
                kernel->args[value[0]].wants_sampler_mask = true;
                kernel->args[value[0]].sampler_mask_offset = value[1];
                continue;
            }
            status = garnet_spv_reflect_arg(out, kernel, what, value);
            const uint32_t info = operands > need + 1u ? id[need + 1u] : 0u;
            if (status == GARNET_SPV_OK && info != 0u && info < bound && string_at[info] != 0u) {
                const size_t s = string_at[info];
                const uint32_t swc = garnet_spv_read_u32(bytes, s) >> 16u;
                garnet_spv_arg *a = &kernel->args[value[0]];
                if (!garnet_spv_read_string(bytes, s + 2u, s + swc, a->name, sizeof(a->name), NULL)) a->name[0] = '\0';
            }
        } else if (what == GARNET_SPV_REFL_LITERAL_SAMPLER) {
            uint32_t value[3] = { 0u };
            for (uint32_t i = 0u; i < 3u && status == GARNET_SPV_OK; ++i) {
                if (operands < 3u || id[i] >= bound || !has_const_u32[id[i]]) status = GARNET_SPV_ERR_INVALID_ID;
                else value[i] = const_u32[id[i]];
            }
            if (status != GARNET_SPV_OK) break;
            const char *problem = garnet_spv_sampler_problem(value[2]);
            if (problem) {
                status = garnet_spv_refuse(out, "literal sampler cannot be created", problem);
                break;
            }
            if (value[0] >= GARNET_SPV_MAX_SETS || out->literal_sampler_count >= GARNET_SPV_MAX_LITERAL_SAMPLERS) {
                status = garnet_spv_refuse(out, "literal sampler set number or count too high", "");
                break;
            }
            for (uint32_t i = 0u; i < out->literal_sampler_count; ++i) {
                if (out->literal_samplers[i].descriptor_set == value[0] &&
                    out->literal_samplers[i].binding == value[1]) {
                    status = GARNET_SPV_ERR_DUPLICATE_BINDING;
                }
            }
            garnet_spv_literal_sampler *s = &out->literal_samplers[out->literal_sampler_count++];
            s->descriptor_set = value[0];
            s->binding = value[1];
            s->mask = value[2];
        } else if (what == GARNET_SPV_REFL_SPEC_WG_SIZE) {
            for (uint32_t d = 0u; d < 3u && status == GARNET_SPV_OK; ++d) {
                if (operands < 3u || id[d] >= bound || !has_const_u32[id[d]]) {
                    status = GARNET_SPV_ERR_INVALID_ID;
                    break;
                }
                for (uint32_t k = 0u; k < out->kernel_count; ++k) {
                    if (!out->kernels[k].local_is_spec[d] || out->kernels[k].local_spec_id[d] != const_u32[id[d]]) {
                        status = garnet_spv_refuse(out, "work-group size specialisation constants not found", "");
                    }
                }
            }
        } else if (!(what >= GARNET_SPV_REFL_SPEC_GLOBAL_OFFSET &&
                     what < GARNET_SPV_REFL_PUSH_FIRST + GARNET_SPV_PUSH_COUNT) &&
                   what != GARNET_SPV_REFL_WORKGROUP_VARIABLE_SIZE) {
            char detail[96];
            snprintf(detail, sizeof(detail), "%s (%u)", garnet_spv_refl_name(what), what);
            status = garnet_spv_refuse(out, "unsupported reflection instruction", detail);
        }
    }

    if (status == GARNET_SPV_OK && !out->reflected && (wants_kernel || out->literal_sampler_count != 0u)) {
        status = GARNET_SPV_ERR_INVALID_ID;
    }
    for (uint32_t k = 0u; k < out->kernel_count && status == GARNET_SPV_OK && out->reflected; ++k) {
        status = described[k] ? garnet_spv_count_descriptors(out, &out->kernels[k])
                              : garnet_spv_refuse(out, "no reflection for kernel", out->kernels[k].name);
    }
    free(string_at);
    free(kernel_of);
    return status;
}

static inline garnet_spv_status garnet_spv_parse(const void *data, size_t byte_len, garnet_spv_module *out) {
    if (!data || !out) return GARNET_SPV_ERR_NULL_INPUT;
    memset(out, 0, sizeof(*out));
    if (byte_len < 20u) return GARNET_SPV_ERR_TRUNCATED;
    if ((byte_len & 3u) != 0u) return GARNET_SPV_ERR_BAD_ALIGNMENT;

    const uint8_t *bytes = (const uint8_t *)data;
    const size_t word_count = byte_len / 4u;
    if (garnet_spv_read_u32(bytes, 0u) != GARNET_SPV_MAGIC) return GARNET_SPV_ERR_BAD_MAGIC;

    const uint32_t version = garnet_spv_read_u32(bytes, 1u);
    const uint32_t bound = garnet_spv_read_u32(bytes, 3u);
    if (bound == 0u || bound > GARNET_SPV_MAX_BOUND) return GARNET_SPV_ERR_BAD_BOUND;

    out->version_major = (version >> 16u) & 0xFFu;
    out->version_minor = (version >> 8u) & 0xFFu;
    out->bound = bound;

    /* Pass 1: validate instruction stream framing strictly before allocating */
    size_t pos = 5u;
    while (pos < word_count) {
        const uint32_t inst = garnet_spv_read_u32(bytes, pos);
        const uint32_t wc = inst >> 16u;
        if (wc == 0u || wc > word_count - pos) return GARNET_SPV_ERR_BAD_WORD_COUNT;
        pos += wc;
    }

    garnet_spv_type_info *types = (garnet_spv_type_info *)calloc(bound, sizeof(*types));
    garnet_spv_var_info *vars = (garnet_spv_var_info *)calloc(bound, sizeof(*vars));
    uint32_t *const_u32 = (uint32_t *)calloc(bound, sizeof(*const_u32));
    bool *has_const_u32 = (bool *)calloc(bound, sizeof(*has_const_u32));
    garnet_spv_member_name *member_names =
        (garnet_spv_member_name *)calloc(GARNET_SPV_MAX_ARGS * 4u, sizeof(*member_names));
    uint32_t member_name_count = 0u;
    if (!types || !vars || !const_u32 || !has_const_u32 || !member_names) {
        free(types);
        free(vars);
        free(const_u32);
        free(has_const_u32);
        free(member_names);
        return GARNET_SPV_ERR_OUT_OF_MEMORY;
    }

    garnet_spv_status status = GARNET_SPV_OK;
    uint32_t wg_size_id = 0u;
    uint32_t wg_component_ids[3] = { 0u, 0u, 0u };
    uint32_t reflection_id = 0u;
    garnet_spv_ndrange ndrange;
    memset(&ndrange, 0, sizeof(ndrange));

    /* Pass 2: collect entry points, execution modes, decorations, names, types, variables, spec constants */
    pos = 5u;
    while (pos < word_count && status == GARNET_SPV_OK) {
        const uint32_t inst = garnet_spv_read_u32(bytes, pos);
        const uint32_t wc = inst >> 16u;
        const uint32_t op = inst & 0xFFFFu;

        switch (op) {
            case GARNET_SPV_OP_CAPABILITY: {
                if (wc < 2u) {
                    status = GARNET_SPV_ERR_BAD_WORD_COUNT;
                } else if (out->capability_count >= GARNET_SPV_MAX_CAPABILITIES) {
                    status = garnet_spv_refuse(out, "too many SPIR-V capabilities", "");
                } else {
                    out->capabilities[out->capability_count++] = garnet_spv_read_u32(bytes, pos + 1u);
                }
                break;
            }
            case GARNET_SPV_OP_ENTRY_POINT: {
                if (wc < 4u) {
                    status = GARNET_SPV_ERR_BAD_WORD_COUNT;
                    break;
                }
                const uint32_t exec_model = garnet_spv_read_u32(bytes, pos + 1u);
                const uint32_t entry_id = garnet_spv_read_u32(bytes, pos + 2u);
                if (entry_id == 0u || entry_id >= bound) {
                    status = GARNET_SPV_ERR_INVALID_ID;
                    break;
                }
                char ep_name[GARNET_SPV_MAX_NAME];
                size_t name_words = 0u;
                if (!garnet_spv_read_string(bytes, pos + 3u, pos + wc, ep_name, sizeof(ep_name), &name_words)) {
                    status = GARNET_SPV_ERR_BAD_STRING;
                    break;
                }
                if (exec_model == GARNET_SPV_EXEC_MODEL_GL_COMPUTE || exec_model == GARNET_SPV_EXEC_MODEL_KERNEL) {
                    if (out->kernel_count >= GARNET_SPV_MAX_KERNELS) {
                        status = GARNET_SPV_ERR_TOO_MANY_KERNELS;
                        break;
                    }
                    garnet_spv_kernel *k = &out->kernels[out->kernel_count++];
                    k->entry_id = entry_id;
                    k->exec_model = exec_model;
                    memcpy(k->name, ep_name, sizeof(k->name));
                }
                break;
            }
            case GARNET_SPV_OP_EXECUTION_MODE: {
                if (wc < 3u) {
                    status = GARNET_SPV_ERR_BAD_WORD_COUNT;
                    break;
                }
                const uint32_t ep_id = garnet_spv_read_u32(bytes, pos + 1u);
                const uint32_t mode = garnet_spv_read_u32(bytes, pos + 2u);
                if (mode == GARNET_SPV_EXEC_MODE_LOCAL_SIZE) {
                    if (wc < 6u) {
                        status = GARNET_SPV_ERR_BAD_WORD_COUNT;
                        break;
                    }
                    const uint32_t lx = garnet_spv_read_u32(bytes, pos + 3u);
                    const uint32_t ly = garnet_spv_read_u32(bytes, pos + 4u);
                    const uint32_t lz = garnet_spv_read_u32(bytes, pos + 5u);
                    for (uint32_t i = 0u; i < out->kernel_count; ++i) {
                        if (out->kernels[i].entry_id == ep_id) {
                            out->kernels[i].local_size[0] = lx;
                            out->kernels[i].local_size[1] = ly;
                            out->kernels[i].local_size[2] = lz;
                            out->kernels[i].has_local_size = true;
                        }
                    }
                }
                break;
            }
            case GARNET_SPV_OP_NAME: {
                if (wc >= 3u) {
                    const uint32_t target = garnet_spv_read_u32(bytes, pos + 1u);
                    if (target > 0u && target < bound) {
                        char tmp[GARNET_SPV_MAX_NAME];
                        if (garnet_spv_read_string(bytes, pos + 2u, pos + wc, tmp, sizeof(tmp), NULL)) {
                            memcpy(vars[target].name, tmp, sizeof(vars[target].name));
                        }
                    }
                }
                break;
            }
            case GARNET_SPV_OP_MEMBER_NAME: {
                if (wc >= 4u && member_name_count < GARNET_SPV_MAX_ARGS * 4u) {
                    const uint32_t st_id = garnet_spv_read_u32(bytes, pos + 1u);
                    const uint32_t midx = garnet_spv_read_u32(bytes, pos + 2u);
                    char tmp[GARNET_SPV_MAX_NAME];
                    if (st_id > 0u && st_id < bound &&
                        garnet_spv_read_string(bytes, pos + 3u, pos + wc, tmp, sizeof(tmp), NULL)) {
                        member_names[member_name_count].struct_id = st_id;
                        member_names[member_name_count].member_index = midx;
                        memcpy(member_names[member_name_count].name, tmp, sizeof(tmp));
                        member_name_count++;
                    }
                }
                break;
            }
            case GARNET_SPV_OP_DECORATE: {
                if (wc < 3u) {
                    status = GARNET_SPV_ERR_BAD_WORD_COUNT;
                    break;
                }
                const uint32_t target = garnet_spv_read_u32(bytes, pos + 1u);
                const uint32_t dec = garnet_spv_read_u32(bytes, pos + 2u);
                if (target == 0u || target >= bound) {
                    status = GARNET_SPV_ERR_INVALID_ID;
                    break;
                }
                if (dec == GARNET_SPV_DEC_DESCRIPTOR_SET) {
                    if (wc < 4u) {
                        status = GARNET_SPV_ERR_BAD_WORD_COUNT;
                        break;
                    }
                    vars[target].has_set = true;
                    vars[target].descriptor_set = garnet_spv_read_u32(bytes, pos + 3u);
                } else if (dec == GARNET_SPV_DEC_BINDING) {
                    if (wc < 4u) {
                        status = GARNET_SPV_ERR_BAD_WORD_COUNT;
                        break;
                    }
                    vars[target].has_binding = true;
                    vars[target].binding = garnet_spv_read_u32(bytes, pos + 3u);
                } else if (dec == GARNET_SPV_DEC_SPEC_ID) {
                    if (wc < 4u) {
                        status = GARNET_SPV_ERR_BAD_WORD_COUNT;
                        break;
                    }
                    vars[target].has_spec_id = true;
                    vars[target].spec_id = garnet_spv_read_u32(bytes, pos + 3u);
                } else if (dec == GARNET_SPV_DEC_BUILTIN) {
                    if (wc < 4u) {
                        status = GARNET_SPV_ERR_BAD_WORD_COUNT;
                        break;
                    }
                    const uint32_t builtin = garnet_spv_read_u32(bytes, pos + 3u);
                    if (builtin == GARNET_SPV_BUILTIN_WORKGROUP_SIZE) wg_size_id = target;
                    if (builtin == GARNET_SPV_BUILTIN_GLOBAL_INVOCATION_ID) ndrange.uses_global_id = true;
                    if (builtin == GARNET_SPV_BUILTIN_WORKGROUP_ID) ndrange.uses_workgroup_id = true;
                    if (builtin == GARNET_SPV_BUILTIN_NUM_WORKGROUPS) ndrange.uses_num_workgroups = true;
                } else if (dec == GARNET_SPV_DEC_BUFFER_BLOCK) {
                    types[target].is_buffer_block = true;
                }
                break;
            }
            case GARNET_SPV_OP_MEMBER_DECORATE: {
                if (wc < 4u) {
                    status = GARNET_SPV_ERR_BAD_WORD_COUNT;
                    break;
                }
                const uint32_t st_id = garnet_spv_read_u32(bytes, pos + 1u);
                const uint32_t member = garnet_spv_read_u32(bytes, pos + 2u);
                const uint32_t dec = garnet_spv_read_u32(bytes, pos + 3u);
                if (st_id == 0u || st_id >= bound) {
                    status = GARNET_SPV_ERR_INVALID_ID;
                    break;
                }
                if (dec == GARNET_SPV_DEC_OFFSET) {
                    if (wc < 5u) {
                        status = GARNET_SPV_ERR_BAD_WORD_COUNT;
                        break;
                    }
                    if (member < GARNET_SPV_MAX_ARGS) {
                        types[st_id].member_offsets[member] = garnet_spv_read_u32(bytes, pos + 4u);
                        types[st_id].member_has_offset[member] = true;
                    }
                }
                break;
            }
            case GARNET_SPV_OP_TYPE_VOID:
            case GARNET_SPV_OP_TYPE_BOOL:
            case GARNET_SPV_OP_TYPE_SAMPLER: {
                if (wc < 2u) {
                    status = GARNET_SPV_ERR_BAD_WORD_COUNT;
                    break;
                }
                const uint32_t id = garnet_spv_read_u32(bytes, pos + 1u);
                if (id == 0u || id >= bound) {
                    status = GARNET_SPV_ERR_INVALID_ID;
                    break;
                }
                types[id].opcode = op;
                break;
            }
            case GARNET_SPV_OP_TYPE_INT:
            case GARNET_SPV_OP_TYPE_FLOAT: {
                if (wc < 3u) {
                    status = GARNET_SPV_ERR_BAD_WORD_COUNT;
                    break;
                }
                const uint32_t id = garnet_spv_read_u32(bytes, pos + 1u);
                if (id == 0u || id >= bound) {
                    status = GARNET_SPV_ERR_INVALID_ID;
                    break;
                }
                types[id].opcode = op;
                types[id].width_bits = garnet_spv_read_u32(bytes, pos + 2u);
                break;
            }
            case GARNET_SPV_OP_TYPE_VECTOR:
            case GARNET_SPV_OP_TYPE_MATRIX: {
                if (wc < 4u) {
                    status = GARNET_SPV_ERR_BAD_WORD_COUNT;
                    break;
                }
                const uint32_t id = garnet_spv_read_u32(bytes, pos + 1u);
                if (id == 0u || id >= bound) {
                    status = GARNET_SPV_ERR_INVALID_ID;
                    break;
                }
                types[id].opcode = op;
                types[id].elem_type_id = garnet_spv_read_u32(bytes, pos + 2u);
                types[id].count = garnet_spv_read_u32(bytes, pos + 3u);
                break;
            }
            case GARNET_SPV_OP_TYPE_IMAGE:
            case GARNET_SPV_OP_TYPE_SAMPLED_IMAGE:
            case GARNET_SPV_OP_TYPE_RUNTIME_ARRAY: {
                if (wc < 3u) {
                    status = GARNET_SPV_ERR_BAD_WORD_COUNT;
                    break;
                }
                const uint32_t id = garnet_spv_read_u32(bytes, pos + 1u);
                if (id == 0u || id >= bound) {
                    status = GARNET_SPV_ERR_INVALID_ID;
                    break;
                }
                types[id].opcode = op;
                types[id].elem_type_id = garnet_spv_read_u32(bytes, pos + 2u);
                break;
            }
            case GARNET_SPV_OP_TYPE_ARRAY: {
                if (wc < 4u) {
                    status = GARNET_SPV_ERR_BAD_WORD_COUNT;
                    break;
                }
                const uint32_t id = garnet_spv_read_u32(bytes, pos + 1u);
                if (id == 0u || id >= bound) {
                    status = GARNET_SPV_ERR_INVALID_ID;
                    break;
                }
                types[id].opcode = op;
                types[id].elem_type_id = garnet_spv_read_u32(bytes, pos + 2u);
                types[id].count = garnet_spv_read_u32(bytes, pos + 3u); /* length constant ID */
                break;
            }
            case GARNET_SPV_OP_TYPE_STRUCT: {
                if (wc < 2u) {
                    status = GARNET_SPV_ERR_BAD_WORD_COUNT;
                    break;
                }
                const uint32_t id = garnet_spv_read_u32(bytes, pos + 1u);
                if (id == 0u || id >= bound) {
                    status = GARNET_SPV_ERR_INVALID_ID;
                    break;
                }
                types[id].opcode = op;
                const uint32_t n = wc - 2u;
                types[id].member_count = (n < GARNET_SPV_MAX_ARGS) ? n : GARNET_SPV_MAX_ARGS;
                for (uint32_t i = 0u; i < types[id].member_count; ++i) {
                    types[id].member_types[i] = garnet_spv_read_u32(bytes, pos + 2u + i);
                }
                break;
            }
            case GARNET_SPV_OP_TYPE_POINTER: {
                if (wc < 4u) {
                    status = GARNET_SPV_ERR_BAD_WORD_COUNT;
                    break;
                }
                const uint32_t id = garnet_spv_read_u32(bytes, pos + 1u);
                if (id == 0u || id >= bound) {
                    status = GARNET_SPV_ERR_INVALID_ID;
                    break;
                }
                types[id].opcode = op;
                types[id].storage_class = garnet_spv_read_u32(bytes, pos + 2u);
                types[id].elem_type_id = garnet_spv_read_u32(bytes, pos + 3u);
                break;
            }
            case GARNET_SPV_OP_CONSTANT:
            case GARNET_SPV_OP_SPEC_CONSTANT:
            case GARNET_SPV_OP_SPEC_CONSTANT_TRUE:
            case GARNET_SPV_OP_SPEC_CONSTANT_FALSE: {
                if (wc < 3u) {
                    status = GARNET_SPV_ERR_BAD_WORD_COUNT;
                    break;
                }
                const uint32_t type_id = garnet_spv_read_u32(bytes, pos + 1u);
                const uint32_t id = garnet_spv_read_u32(bytes, pos + 2u);
                if (id == 0u || id >= bound || type_id == 0u || type_id >= bound) {
                    status = GARNET_SPV_ERR_INVALID_ID;
                    break;
                }
                uint32_t val = 0u;
                if (op == GARNET_SPV_OP_SPEC_CONSTANT_TRUE) {
                    val = 1u;
                } else if (op == GARNET_SPV_OP_SPEC_CONSTANT_FALSE) {
                    val = 0u;
                } else if (wc >= 4u) {
                    val = garnet_spv_read_u32(bytes, pos + 3u);
                }
                const_u32[id] = val;
                has_const_u32[id] = true;
                if (op != GARNET_SPV_OP_CONSTANT && vars[id].has_spec_id &&
                    out->spec_const_count < GARNET_SPV_MAX_SPEC_CONSTANTS) {
                    garnet_spv_spec_const *sc = &out->spec_consts[out->spec_const_count++];
                    sc->id = id;
                    sc->spec_id = vars[id].spec_id;
                    sc->size_bytes = garnet_spv_type_size_bytes(types, bound, type_id, 0u);
                    if (sc->size_bytes == 0u) sc->size_bytes = 4u;
                    sc->default_value = val;
                }
                break;
            }
            case GARNET_SPV_OP_EXT_INST_IMPORT: {
                static const char prefix[] = "NonSemantic.ClspvReflection.";
                char set_name[GARNET_SPV_MAX_NAME];
                if (wc >= 3u &&
                    garnet_spv_read_string(bytes, pos + 2u, pos + wc, set_name, sizeof(set_name), NULL) &&
                    strncmp(set_name, prefix, sizeof(prefix) - 1u) == 0) {
                    reflection_id = garnet_spv_read_u32(bytes, pos + 1u);
                }
                break;
            }
            case GARNET_SPV_OP_EXT_INST: {
                if (wc < 5u || reflection_id == 0u || garnet_spv_read_u32(bytes, pos + 3u) != reflection_id) break;
                const uint32_t what = garnet_spv_read_u32(bytes, pos + 4u);
                uint32_t want = 0u;
                if (what == GARNET_SPV_REFL_SPEC_GLOBAL_OFFSET) want = 3u;
                if (what == GARNET_SPV_REFL_SPEC_WORK_DIM) want = 1u;
                if (what >= GARNET_SPV_REFL_PUSH_FIRST && what < GARNET_SPV_REFL_PUSH_FIRST + GARNET_SPV_PUSH_COUNT) {
                    want = 2u;
                }
                if (want == 0u) break;
                if (wc < 5u + want) {
                    status = GARNET_SPV_ERR_BAD_WORD_COUNT;
                    break;
                }
                uint32_t value[3] = { 0u, 0u, 0u };
                for (uint32_t i = 0u; i < want; ++i) {
                    const uint32_t id = garnet_spv_read_u32(bytes, pos + 5u + i);
                    if (id >= bound || !has_const_u32[id]) {
                        status = GARNET_SPV_ERR_INVALID_ID;
                        break;
                    }
                    value[i] = const_u32[id];
                }
                if (status != GARNET_SPV_OK) break;
                if (what == GARNET_SPV_REFL_SPEC_GLOBAL_OFFSET) {
                    ndrange.has_spec_global_offset = true;
                    memcpy(ndrange.spec_global_offset, value, sizeof(value));
                } else if (what == GARNET_SPV_REFL_SPEC_WORK_DIM) {
                    ndrange.has_spec_work_dim = true;
                    ndrange.spec_work_dim = value[0];
                } else {
                    /* 256 is the largest push block the runtime fills (GARNET_CL_MAX_PUSH_BYTES). */
                    if ((value[1] != 12u && value[1] != 24u) || value[0] > 256u - value[1]) {
                        status = GARNET_SPV_ERR_OVERFLOW;
                        break;
                    }
                    ndrange.push[what - GARNET_SPV_REFL_PUSH_FIRST].offset = value[0];
                    ndrange.push[what - GARNET_SPV_REFL_PUSH_FIRST].size = value[1];
                }
                break;
            }
            case GARNET_SPV_OP_CONSTANT_COMPOSITE:
            case GARNET_SPV_OP_SPEC_CONSTANT_COMPOSITE: {
                if (wc == 6u && wg_size_id != 0u && garnet_spv_read_u32(bytes, pos + 2u) == wg_size_id) {
                    for (uint32_t d = 0u; d < 3u; ++d) {
                        wg_component_ids[d] = garnet_spv_read_u32(bytes, pos + 3u + d);
                    }
                }
                break;
            }
            case GARNET_SPV_OP_VARIABLE: {
                if (wc < 4u) {
                    status = GARNET_SPV_ERR_BAD_WORD_COUNT;
                    break;
                }
                const uint32_t ptr_type = garnet_spv_read_u32(bytes, pos + 1u);
                const uint32_t id = garnet_spv_read_u32(bytes, pos + 2u);
                const uint32_t sc = garnet_spv_read_u32(bytes, pos + 3u);
                if (id == 0u || id >= bound || ptr_type == 0u || ptr_type >= bound) {
                    status = GARNET_SPV_ERR_INVALID_ID;
                    break;
                }
                vars[id].present = true;
                vars[id].type_id = ptr_type;
                vars[id].storage_class = sc;
                break;
            }
            default:
                break;
        }
        pos += wc;
    }

    if (status == GARNET_SPV_OK && out->kernel_count == 0u) {
        status = GARNET_SPV_ERR_NO_ENTRY_POINT;
    }

    if (status == GARNET_SPV_OK && wg_size_id != 0u) {
        for (uint32_t d = 0u; d < 3u && status == GARNET_SPV_OK; ++d) {
            const uint32_t id = wg_component_ids[d];
            if (id == 0u || id >= bound || !has_const_u32[id]) {
                status = GARNET_SPV_ERR_INVALID_ID;
                break;
            }
            for (uint32_t k = 0u; k < out->kernel_count; ++k) {
                out->kernels[k].local_size[d] = const_u32[id];
                out->kernels[k].local_is_spec[d] = vars[id].has_spec_id;
                out->kernels[k].local_spec_id[d] = vars[id].spec_id;
                out->kernels[k].has_local_size = true;
            }
        }
    }

    if (status == GARNET_SPV_OK && reflection_id != 0u) {
        status = garnet_spv_reflect(bytes, word_count, bound, reflection_id, const_u32, has_const_u32, out);
    }

    /* Pass 3: push block size, static __local bytes, and the argument table of an unreflected module */
    if (status == GARNET_SPV_OK) {
        garnet_spv_arg collected[GARNET_SPV_MAX_ARGS];
        uint32_t collected_count = 0u;
        uint32_t max_push_end = 0u;
        uint32_t desc_count = 0u;
        uint32_t max_set = 0u;
        uint32_t static_local = 0u;

        for (uint32_t id = 1u; id < bound && status == GARNET_SPV_OK; ++id) {
            if (!vars[id].present) continue;
            const uint32_t sc = vars[id].storage_class;
            const uint32_t ptr_id = vars[id].type_id;
            const uint32_t pointee_id = (ptr_id < bound && types[ptr_id].opcode == GARNET_SPV_OP_TYPE_POINTER)
                                            ? types[ptr_id].elem_type_id
                                            : 0u;

            if (sc == GARNET_SPV_STORAGE_STORAGE_BUFFER || sc == GARNET_SPV_STORAGE_UNIFORM ||
                sc == GARNET_SPV_STORAGE_UNIFORM_CONSTANT) {
                if (out->reflected || !vars[id].has_binding) continue;
                const uint32_t dset = vars[id].has_set ? vars[id].descriptor_set : 0u;
                const uint32_t dbind = vars[id].binding;

                /* Reject duplicate (set, binding) pairs */
                for (uint32_t j = 0u; j < collected_count; ++j) {
                    if (collected[j].kind != GARNET_SPV_ARG_SCALAR &&
                        collected[j].kind != GARNET_SPV_ARG_LOCAL_MEM &&
                        collected[j].descriptor_set == dset && collected[j].binding == dbind) {
                        status = GARNET_SPV_ERR_DUPLICATE_BINDING;
                        break;
                    }
                }
                if (status != GARNET_SPV_OK) break;
                if (collected_count >= GARNET_SPV_MAX_ARGS) {
                    status = GARNET_SPV_ERR_TOO_MANY_ARGS;
                    break;
                }

                garnet_spv_arg *a = &collected[collected_count++];
                memset(a, 0, sizeof(*a));
                a->descriptor_set = dset;
                a->binding = dbind;
                a->size_bytes = (uint32_t)sizeof(void *);
                memcpy(a->name, vars[id].name, sizeof(a->name));

                if (sc == GARNET_SPV_STORAGE_UNIFORM_CONSTANT && pointee_id < bound) {
                    if (types[pointee_id].opcode == GARNET_SPV_OP_TYPE_SAMPLER) {
                        a->kind = GARNET_SPV_ARG_SAMPLER;
                    } else {
                        a->kind = GARNET_SPV_ARG_IMAGE;
                    }
                } else if (sc == GARNET_SPV_STORAGE_UNIFORM && pointee_id < bound &&
                           !types[pointee_id].is_buffer_block) {
                    a->kind = GARNET_SPV_ARG_UNIFORM_BUFFER;
                } else {
                    a->kind = GARNET_SPV_ARG_BUFFER;
                }
                desc_count++;
                if (dset > max_set) max_set = dset;
            } else if (sc == GARNET_SPV_STORAGE_PUSH_CONSTANT && pointee_id > 0u && pointee_id < bound &&
                       types[pointee_id].opcode == GARNET_SPV_OP_TYPE_STRUCT) {
                const garnet_spv_type_info *st = &types[pointee_id];
                uint32_t running_off = 0u;
                for (uint32_t m = 0u; m < st->member_count; ++m) {
                    const uint32_t msz = garnet_spv_type_size_bytes(types, bound, st->member_types[m], 0u);
                    if (msz == 0u) continue;
                    const uint32_t off = st->member_has_offset[m] ? st->member_offsets[m] : running_off;
                    if (off > UINT32_MAX - msz) {
                        status = GARNET_SPV_ERR_OVERFLOW;
                        break;
                    }
                    bool runtime_filled = out->reflected; /* or described by reflection */
                    for (uint32_t p = 0u; p < GARNET_SPV_PUSH_COUNT; ++p) {
                        if (ndrange.push[p].size != 0u && off >= ndrange.push[p].offset &&
                            off - ndrange.push[p].offset < ndrange.push[p].size) {
                            runtime_filled = true;
                        }
                    }
                    if (runtime_filled) {
                        running_off = off + msz;
                        if (running_off > max_push_end) max_push_end = running_off;
                        continue;
                    }
                    if (collected_count >= GARNET_SPV_MAX_ARGS) {
                        status = GARNET_SPV_ERR_TOO_MANY_ARGS;
                        break;
                    }
                    garnet_spv_arg *a = &collected[collected_count++];
                    memset(a, 0, sizeof(*a));
                    a->kind = GARNET_SPV_ARG_SCALAR;
                    a->push_offset = off;
                    a->size_bytes = msz;
                    for (uint32_t mn = 0u; mn < member_name_count; ++mn) {
                        if (member_names[mn].struct_id == pointee_id && member_names[mn].member_index == m) {
                            memcpy(a->name, member_names[mn].name, sizeof(a->name));
                            break;
                        }
                    }
                    running_off = off + msz;
                    if (running_off > max_push_end) max_push_end = running_off;
                }
            } else if (sc == GARNET_SPV_STORAGE_WORKGROUP && pointee_id > 0u && pointee_id < bound) {
                /* A __local pointer argument is an array whose length is a specialisation
                 * constant. Any other Workgroup variable is declared inside a kernel. */
                uint32_t len_id = 0u;
                uint32_t elem_sz = 0u;
                uint32_t bytes = 0u;
                if (types[pointee_id].opcode == GARNET_SPV_OP_TYPE_ARRAY) {
                    elem_sz = garnet_spv_type_size_bytes(types, bound, types[pointee_id].elem_type_id, 0u);
                    len_id = types[pointee_id].count;
                    if (len_id > 0u && len_id < bound && has_const_u32[len_id] && elem_sz > 0u) {
                        if (const_u32[len_id] > UINT32_MAX / elem_sz) {
                            status = GARNET_SPV_ERR_OVERFLOW;
                            break;
                        }
                        bytes = elem_sz * const_u32[len_id];
                    }
                } else {
                    bytes = garnet_spv_type_size_bytes(types, bound, pointee_id, 0u);
                }
                if (len_id == 0u || len_id >= bound || !vars[len_id].has_spec_id) {
                    static_local = bytes > UINT32_MAX - static_local ? UINT32_MAX : static_local + bytes;
                    continue;
                }
                if (out->reflected) continue;
                if (collected_count >= GARNET_SPV_MAX_ARGS) {
                    status = GARNET_SPV_ERR_TOO_MANY_ARGS;
                    break;
                }
                garnet_spv_arg *a = &collected[collected_count++];
                memset(a, 0, sizeof(*a));
                a->kind = GARNET_SPV_ARG_LOCAL_MEM;
                memcpy(a->name, vars[id].name, sizeof(a->name));
                a->has_spec_id = true;
                a->spec_id = vars[len_id].spec_id;
                a->elem_bytes = elem_sz;
                a->size_bytes = bytes;
            }
        }

        for (uint32_t p = 0u; p < GARNET_SPV_PUSH_COUNT; ++p) {
            /* a requested value outside every push block would be written nowhere */
            if (ndrange.push[p].size != 0u && ndrange.push[p].offset + ndrange.push[p].size > max_push_end) {
                status = GARNET_SPV_ERR_OVERFLOW;
            }
        }

        if (status == GARNET_SPV_OK) {
            /* Deterministic insertion sort: descriptors (set, binding), push scalars (offset), local mem */
            for (uint32_t i = 1u; i < collected_count; ++i) {
                garnet_spv_arg key = collected[i];
                uint32_t j = i;
                while (j > 0u && garnet_spv_arg_compare(&collected[j - 1u], &key) > 0) {
                    collected[j] = collected[j - 1u];
                    j--;
                }
                collected[j] = key;
            }

            /* Align push constant range up to 4 bytes per Vulkan spec */
            if (max_push_end > UINT32_MAX - 3u) {
                status = GARNET_SPV_ERR_OVERFLOW;
            } else {
                const uint32_t aligned_push = (max_push_end + 3u) & ~3u;
                for (uint32_t k = 0u; k < out->kernel_count; ++k) {
                    garnet_spv_kernel *kernel = &out->kernels[k];
                    uint32_t push_end = aligned_push;
                    if (out->reflected) {
                        for (uint32_t i = 0u; i < kernel->arg_count; ++i) {
                            const garnet_spv_arg *a = &kernel->args[i];
                            const uint32_t end = (a->push_offset + a->size_bytes + 3u) & ~3u;
                            if (a->kind == GARNET_SPV_ARG_SCALAR && a->pod == GARNET_SPV_POD_PUSH && end > push_end) {
                                push_end = end;
                            }
                            if (a->wants_sampler_mask && a->sampler_mask_offset + 4u > push_end) {
                                push_end = a->sampler_mask_offset + 4u;
                            }
                        }
                    } else {
                        kernel->arg_count = collected_count;
                        memcpy(kernel->args, collected, collected_count * sizeof(garnet_spv_arg));
                        kernel->descriptor_count = desc_count;
                        kernel->max_descriptor_set = max_set;
                    }
                    kernel->push_constant_size = push_end;
                    out->kernels[k].static_local_bytes = static_local;
                    out->kernels[k].ndrange = ndrange;
                }
            }
        }
    }

    free(types);
    free(vars);
    free(const_u32);
    free(has_const_u32);
    free(member_names);
    return status;
}

#endif /* GARNET_CL_SPV_PURE_H */
