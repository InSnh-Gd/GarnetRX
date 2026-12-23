#define _POSIX_C_SOURCE 200809L
#include "garnet_cl_compiler.h"
#include "garnet_cl_internal.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Destroys the Vulkan objects a successful build made: the shader module and the literal samplers. */
static void program_destroy_vk_shader(cl_program prog) {
    if (!prog) return;
    garnet_vk_device *vk = garnet_cl_context_primary_vk(prog->context);
    if (vk && vk->fn.destroy_shader_module && prog->shader_module) {
        vk->fn.destroy_shader_module(vk->device, prog->shader_module, NULL);
    }
    prog->shader_module = VK_NULL_HANDLE;
    for (uint32_t i = 0u; i < GARNET_SPV_MAX_LITERAL_SAMPLERS; ++i) {
        if (vk && prog->literal_samplers[i]) vk->fn.destroy_sampler(vk->device, prog->literal_samplers[i], NULL);
        prog->literal_samplers[i] = VK_NULL_HANDLE;
    }
}

/* The parser has refused every mask Vulkan cannot express. */
static bool program_create_literal_samplers(cl_program prog, garnet_vk_device *vk) {
    for (uint32_t i = 0u; i < prog->spv.literal_sampler_count; ++i) {
        const uint32_t mask = prog->spv.literal_samplers[i].mask;
        VkSamplerCreateInfo sci;
        memset(&sci, 0, sizeof(sci));
        sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        sci.magFilter = (mask & GARNET_SPV_SAMPLER_FILTER_MASK) == GARNET_SPV_SAMPLER_LINEAR ? VK_FILTER_LINEAR
                                                                                            : VK_FILTER_NEAREST;
        sci.minFilter = sci.magFilter;
        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        switch (mask & GARNET_SPV_SAMPLER_ADDRESS_MASK) { /* as clCreateSampler maps the same modes */
            case GARNET_SPV_SAMPLER_CLAMP:
                sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
                break;
            case GARNET_SPV_SAMPLER_REPEAT:
                sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
                break;
            case GARNET_SPV_SAMPLER_MIRRORED_REPEAT:
                sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
                break;
            default: /* none, or clamp to edge */
                sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                break;
        }
        sci.addressModeV = sci.addressModeU;
        sci.addressModeW = sci.addressModeU;
        sci.unnormalizedCoordinates = (mask & GARNET_SPV_SAMPLER_NORMALIZED) ? VK_FALSE : VK_TRUE;
        if (vk->fn.create_sampler(vk->device, &sci, NULL, &prog->literal_samplers[i]) != VK_SUCCESS) return false;
    }
    return true;
}

/* NULL if the device was set up for every capability the module declares, else the first it was not. */
static const char *missing_capability(const garnet_vk_device *vk, const garnet_spv_module *spv, uint32_t *number) {
    for (uint32_t i = 0u; i < spv->capability_count; ++i) {
        uint32_t j = 0u;
        while (j < vk->spirv_cap_count && vk->spirv_caps[j] != spv->capabilities[i]) j++;
        if (j < vk->spirv_cap_count) continue;
        *number = spv->capabilities[i];
        static const struct {
            uint32_t number;
            const char *name;
        } names[] = {
            { 6u, "Kernel" },         { 9u, "Float16" },         { 10u, "Float64" },
            { 11u, "Int64" },         { 12u, "Int64Atomics" },   { 22u, "Int16" },
            { 39u, "Int8" },          { 4433u, "StorageBuffer16BitAccess" },
            { 4434u, "UniformAndStorageBuffer16BitAccess" },     { 4435u, "StoragePushConstant16" },
            { 4441u, "VariablePointersStorageBuffer" },          { 4442u, "VariablePointers" },
            { 4448u, "StorageBuffer8BitAccess" },                { 4449u, "UniformAndStorageBuffer8BitAccess" },
            { 4450u, "StoragePushConstant8" },                   { 5345u, "VulkanMemoryModel" },
            { 5346u, "VulkanMemoryModelDeviceScope" },           { 5347u, "PhysicalStorageBufferAddresses" },
        };
        for (size_t n = 0u; n < sizeof(names) / sizeof(names[0]); ++n) {
            if (names[n].number == *number) return names[n].name;
        }
        return "unknown";
    }
    return NULL;
}

static cl_program alloc_program(cl_context context, cl_int *errcode_ret) {
    struct _cl_program *prog = (struct _cl_program *)calloc(1u, sizeof(*prog));
    if (!prog) {
        if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY;
        return NULL;
    }
    prog->dispatch = &garnet_cl_icd_dispatch_table;
    prog->magic = GARNET_MAGIC_PROGRAM;
    atomic_init(&prog->refcount, 1u);
    pthread_mutex_init(&prog->lock, NULL);
    prog->context = context;
    prog->build_status = CL_BUILD_NONE;
    prog->binary_type = CL_PROGRAM_BINARY_TYPE_NONE;
    clRetainContext(context);
    return prog;
}

cl_program clCreateProgramWithSource(cl_context context, cl_uint count, const char **strings, const size_t *lengths,
                                     cl_int *errcode_ret) {
    if (!garnet_cl_valid_context(context)) {
        if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT;
        return NULL;
    }
    if (count == 0u || !strings) {
        if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
        return NULL;
    }

    size_t total = 0u;
    for (cl_uint i = 0u; i < count; ++i) {
        if (!strings[i]) {
            if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
            return NULL;
        }
        const size_t len = (lengths && lengths[i] > 0u) ? lengths[i] : strlen(strings[i]);
        if (len > SIZE_MAX - 1u - total) {
            if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY;
            return NULL;
        }
        total += len;
    }

    char *src = (char *)malloc(total + 1u);
    if (!src) {
        if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY;
        return NULL;
    }
    size_t pos = 0u;
    for (cl_uint i = 0u; i < count; ++i) {
        const size_t len = (lengths && lengths[i] > 0u) ? lengths[i] : strlen(strings[i]);
        if (len > 0u) {
            memcpy(src + pos, strings[i], len);
            pos += len;
        }
    }
    src[total] = '\0';

    cl_program prog = alloc_program(context, errcode_ret);
    if (!prog) {
        free(src);
        return NULL;
    }
    prog->source = src;
    prog->source_len = total;
    prog->has_source = true;
    if (errcode_ret) *errcode_ret = CL_SUCCESS;
    return prog;
}

cl_program clCreateProgramWithIL(cl_context context, const void *il, size_t length, cl_int *errcode_ret) {
    if (!garnet_cl_valid_context(context)) {
        if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT;
        return NULL;
    }
    if (!il || length == 0u) {
        if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
        return NULL;
    }

    uint8_t *copy = (uint8_t *)malloc(length);
    if (!copy) {
        if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY;
        return NULL;
    }
    memcpy(copy, il, length);

    cl_program prog = alloc_program(context, errcode_ret);
    if (!prog) {
        free(copy);
        return NULL;
    }
    prog->il_bytes = copy;
    prog->il_len = length;
    prog->has_il = true;
    /* The reflected module is several hundred KiB: parse into the program, never onto the stack. */
    const garnet_spv_status parsed = garnet_spv_parse(il, length, &prog->spv);
    if (parsed != GARNET_SPV_OK && parsed != GARNET_SPV_ERR_UNSUPPORTED) {
        clReleaseProgram(prog);
        if (errcode_ret) *errcode_ret = parsed == GARNET_SPV_ERR_OUT_OF_MEMORY ? CL_OUT_OF_HOST_MEMORY : CL_INVALID_VALUE;
        return NULL;
    }
    prog->spv_valid = parsed == GARNET_SPV_OK;

    if (errcode_ret) *errcode_ret = CL_SUCCESS;
    return prog;
}

cl_program clCreateProgramWithBinary(cl_context context, cl_uint num_devices, const cl_device_id *device_list,
                                     const size_t *lengths, const unsigned char **binaries, cl_int *binary_status,
                                     cl_int *errcode_ret) {
    if (!garnet_cl_valid_context(context)) {
        if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT;
        return NULL;
    }
    if (num_devices == 0u || !device_list || !lengths || !binaries) {
        if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
        return NULL;
    }
    for (cl_uint i = 0u; i < num_devices; ++i) {
        if (!garnet_cl_context_has_device(context, device_list[i])) {
            if (errcode_ret) *errcode_ret = CL_INVALID_DEVICE;
            return NULL;
        }
        if (lengths[i] == 0u || !binaries[i]) {
            if (binary_status) binary_status[i] = CL_INVALID_VALUE;
            if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
            return NULL;
        }
    }

    uint8_t *copy = (uint8_t *)malloc(lengths[0]);
    if (!copy) {
        if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY;
        return NULL;
    }
    memcpy(copy, binaries[0], lengths[0]);

    cl_program prog = alloc_program(context, errcode_ret);
    if (!prog) {
        free(copy);
        return NULL;
    }
    prog->il_bytes = copy;
    prog->il_len = lengths[0];
    prog->has_il = true;
    const garnet_spv_status parsed = garnet_spv_parse(copy, lengths[0], &prog->spv);
    if (parsed != GARNET_SPV_OK && parsed != GARNET_SPV_ERR_UNSUPPORTED) {
        const cl_int err = parsed == GARNET_SPV_ERR_OUT_OF_MEMORY ? CL_OUT_OF_HOST_MEMORY : CL_INVALID_BINARY;
        clReleaseProgram(prog);
        for (cl_uint i = 0u; i < num_devices; ++i) {
            if (binary_status) binary_status[i] = err;
        }
        if (errcode_ret) *errcode_ret = err;
        return NULL;
    }
    prog->spv_valid = parsed == GARNET_SPV_OK;
    if (prog->spv_valid) prog->binary_type = CL_PROGRAM_BINARY_TYPE_EXECUTABLE;
    for (cl_uint i = 0u; i < num_devices; ++i) {
        if (binary_status) binary_status[i] = CL_SUCCESS;
    }
    if (errcode_ret) *errcode_ret = CL_SUCCESS;
    return prog;
}

cl_int clRetainProgram(cl_program program) {
    if (!garnet_cl_valid_program(program)) return CL_INVALID_PROGRAM;
    atomic_fetch_add_explicit(&program->refcount, 1u, memory_order_relaxed);
    return CL_SUCCESS;
}

cl_int clReleaseProgram(cl_program program) {
    if (!garnet_cl_valid_program(program)) return CL_INVALID_PROGRAM;
    if (atomic_fetch_sub_explicit(&program->refcount, 1u, memory_order_acq_rel) == 1u) {
        cl_context ctx = program->context;
        program_destroy_vk_shader(program);
        free(program->source);
        free(program->il_bytes);
        free(program->build_options);
        pthread_mutex_destroy(&program->lock);
        program->magic = 0u;
        free(program);
        clReleaseContext(ctx);
    }
    return CL_SUCCESS;
}

static cl_int validate_program_devices(cl_program program, cl_uint num_devices, const cl_device_id *device_list) {
    if ((num_devices > 0u && !device_list) || (num_devices == 0u && device_list != NULL)) {
        return CL_INVALID_VALUE;
    }
    for (cl_uint i = 0u; i < num_devices; ++i) {
        if (!garnet_cl_context_has_device(program->context, device_list[i])) {
            return CL_INVALID_DEVICE;
        }
    }
    return CL_SUCCESS;
}

cl_int clBuildProgram(cl_program program, cl_uint num_devices, const cl_device_id *device_list, const char *options,
                      void (*pfn_notify)(cl_program, void *), void *user_data) {
    if (!garnet_cl_valid_program(program)) return CL_INVALID_PROGRAM;
    if (!pfn_notify && user_data) return CL_INVALID_VALUE;
    const cl_int derr = validate_program_devices(program, num_devices, device_list);
    if (derr != CL_SUCCESS) return derr;

    pthread_mutex_lock(&program->lock);
    if (program->live_kernels != 0u) {
        pthread_mutex_unlock(&program->lock);
        return CL_INVALID_OPERATION;
    }

    if (options && options[0] != '\0' && !garnet_cl_validate_build_options(options)) {
        program->build_status = CL_BUILD_ERROR;
        snprintf(program->build_log, sizeof(program->build_log),
                 "garnet-opencl: rejected unsafe or unsupported build options");
        pthread_mutex_unlock(&program->lock);
        return CL_INVALID_BUILD_OPTIONS;
    }

    free(program->build_options);
    program->build_options = options ? strdup(options) : strdup("");
    program->build_log[0] = '\0';

    if (program->has_source) {
        program_destroy_vk_shader(program);
        free(program->il_bytes);
        program->il_bytes = NULL;
        program->il_len = 0u;
        program->has_il = false;
        program->spv_valid = false;
        program->binary_type = CL_PROGRAM_BINARY_TYPE_NONE; /* until the new module is accepted */

        uint8_t *compiled_spv = NULL;
        size_t compiled_len = 0u;
        const cl_int cerr = garnet_cl_compile_opencl_c(program->source, program->source_len, options, &compiled_spv,
                                                       &compiled_len, program->build_log, sizeof(program->build_log));
        if (cerr != CL_SUCCESS) {
            program->build_status = CL_BUILD_ERROR;
            pthread_mutex_unlock(&program->lock);
            if (pfn_notify) pfn_notify(program, user_data);
            return cerr;
        }
        const garnet_spv_status parsed = garnet_spv_parse(compiled_spv, compiled_len, &program->spv);
        if (parsed != GARNET_SPV_OK) {
            free(compiled_spv);
            program->build_status = CL_BUILD_ERROR;
            snprintf(program->build_log, sizeof(program->build_log), "garnet-opencl: %s",
                     parsed == GARNET_SPV_ERR_UNSUPPORTED ? program->spv.reject_reason
                                                          : "compiler produced invalid SPIR-V module");
            pthread_mutex_unlock(&program->lock);
            if (pfn_notify) pfn_notify(program, user_data);
            return CL_BUILD_PROGRAM_FAILURE;
        }
        program->il_bytes = compiled_spv;
        program->il_len = compiled_len;
        program->has_il = true;
        program->spv_valid = true;
    } else if (!program->has_il) {
        program->build_status = CL_BUILD_ERROR;
        pthread_mutex_unlock(&program->lock);
        return CL_INVALID_BINARY;
    }

    garnet_vk_device *vk = garnet_cl_context_primary_vk(program->context);
    if (!vk || !program->spv_valid) {
        program->build_status = CL_BUILD_ERROR;
        if (program->spv.reject_reason[0] != '\0') {
            snprintf(program->build_log, sizeof(program->build_log), "garnet-opencl: %s", program->spv.reject_reason);
        }
        pthread_mutex_unlock(&program->lock);
        if (pfn_notify) pfn_notify(program, user_data);
        return CL_BUILD_PROGRAM_FAILURE;
    }

    uint32_t capability = 0u;
    const char *missing = missing_capability(vk, &program->spv, &capability);
    if (missing) {
        program->build_status = CL_BUILD_ERROR;
        snprintf(program->build_log, sizeof(program->build_log),
                 "garnet-opencl: the module needs SPIR-V capability %s (%u), which this device or runtime "
                 "does not provide",
                 missing, capability);
        pthread_mutex_unlock(&program->lock);
        if (pfn_notify) pfn_notify(program, user_data);
        return CL_BUILD_PROGRAM_FAILURE;
    }

    program_destroy_vk_shader(program);
    VkShaderModuleCreateInfo smci;
    memset(&smci, 0, sizeof(smci));
    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = program->il_len;
    smci.pCode = (const uint32_t *)program->il_bytes;
    if (vk->fn.create_shader_module(vk->device, &smci, NULL, &program->shader_module) != VK_SUCCESS) {
        program->build_status = CL_BUILD_ERROR;
        snprintf(program->build_log, sizeof(program->build_log), "garnet-opencl: vkCreateShaderModule failed");
        pthread_mutex_unlock(&program->lock);
        if (pfn_notify) pfn_notify(program, user_data);
        return CL_BUILD_PROGRAM_FAILURE;
    }
    if (!program_create_literal_samplers(program, vk)) {
        program_destroy_vk_shader(program);
        program->build_status = CL_BUILD_ERROR;
        snprintf(program->build_log, sizeof(program->build_log), "garnet-opencl: vkCreateSampler failed");
        pthread_mutex_unlock(&program->lock);
        if (pfn_notify) pfn_notify(program, user_data);
        return CL_BUILD_PROGRAM_FAILURE;
    }

    program->build_status = CL_BUILD_SUCCESS;
    program->binary_type = CL_PROGRAM_BINARY_TYPE_EXECUTABLE;
    pthread_mutex_unlock(&program->lock);

    if (pfn_notify) pfn_notify(program, user_data);
    return CL_SUCCESS;
}

cl_int clCompileProgram(cl_program program, cl_uint num_devices, const cl_device_id *device_list, const char *options,
                        cl_uint num_input_headers, const cl_program *input_headers, const char **header_include_names,
                        void (*pfn_notify)(cl_program, void *), void *user_data) {
    if ((num_input_headers > 0u && (!input_headers || !header_include_names)) ||
        (num_input_headers == 0u && (input_headers || header_include_names))) {
        return CL_INVALID_VALUE;
    }
    return clBuildProgram(program, num_devices, device_list, options, pfn_notify, user_data);
}

cl_program clLinkProgram(cl_context context, cl_uint num_devices, const cl_device_id *device_list, const char *options,
                         cl_uint num_input_programs, const cl_program *input_programs,
                         void (*pfn_notify)(cl_program, void *), void *user_data, cl_int *errcode_ret) {
    if (!garnet_cl_valid_context(context)) {
        if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT;
        return NULL;
    }
    if (num_input_programs != 1u || !input_programs || !garnet_cl_valid_program(input_programs[0]) ||
        !input_programs[0]->has_il) {
        if (errcode_ret) *errcode_ret = CL_LINKER_NOT_AVAILABLE;
        return NULL;
    }
    cl_int err = CL_SUCCESS;
    cl_program out = clCreateProgramWithIL(context, input_programs[0]->il_bytes, input_programs[0]->il_len, &err);
    if (!out) {
        if (errcode_ret) *errcode_ret = err;
        return NULL;
    }
    err = clBuildProgram(out, num_devices, device_list, options, pfn_notify, user_data);
    if (err != CL_SUCCESS) {
        clReleaseProgram(out);
        if (errcode_ret) *errcode_ret = err;
        return NULL;
    }
    if (errcode_ret) *errcode_ret = CL_SUCCESS;
    return out;
}

cl_int clUnloadPlatformCompiler(cl_platform_id platform) {
    return (platform == NULL || garnet_cl_valid_platform(platform)) ? CL_SUCCESS : CL_INVALID_PLATFORM;
}

cl_int clUnloadCompiler(void) {
    return CL_SUCCESS;
}

cl_int clSetProgramSpecializationConstant(cl_program program, cl_uint spec_id, size_t spec_size,
                                          const void *spec_value) {
    if (!garnet_cl_valid_program(program)) return CL_INVALID_PROGRAM;
    if (!program->has_il || !program->spv_valid) return CL_INVALID_PROGRAM;
    if (!spec_value || spec_size == 0u || spec_size > 8u) return CL_INVALID_VALUE;

    pthread_mutex_lock(&program->lock);
    bool found = false;
    uint32_t expected_size = 0u;
    for (uint32_t i = 0u; i < program->spv.spec_const_count; ++i) {
        if (program->spv.spec_consts[i].spec_id == spec_id) {
            found = true;
            expected_size = program->spv.spec_consts[i].size_bytes;
            break;
        }
    }
    if (!found) {
        pthread_mutex_unlock(&program->lock);
        return CL_INVALID_SPEC_ID;
    }
    if (expected_size > 0u && spec_size != expected_size) {
        pthread_mutex_unlock(&program->lock);
        return CL_INVALID_VALUE;
    }

    for (uint32_t i = 0u; i < program->spec_override_count; ++i) {
        if (program->spec_overrides[i].spec_id == spec_id) {
            program->spec_overrides[i].size_bytes = (uint32_t)spec_size;
            memcpy(program->spec_overrides[i].value, spec_value, spec_size);
            pthread_mutex_unlock(&program->lock);
            return CL_SUCCESS;
        }
    }
    if (program->spec_override_count >= GARNET_SPV_MAX_SPEC_CONSTANTS) {
        pthread_mutex_unlock(&program->lock);
        return CL_OUT_OF_HOST_MEMORY;
    }
    garnet_cl_spec_override *ov = &program->spec_overrides[program->spec_override_count++];
    ov->set = true;
    ov->spec_id = spec_id;
    ov->size_bytes = (uint32_t)spec_size;
    memcpy(ov->value, spec_value, spec_size);
    pthread_mutex_unlock(&program->lock);
    return CL_SUCCESS;
}

cl_int clGetProgramInfo(cl_program program, cl_program_info param_name, size_t param_value_size, void *param_value,
                        size_t *param_value_size_ret) {
    if (!garnet_cl_valid_program(program)) return CL_INVALID_PROGRAM;
    switch (param_name) {
        case CL_PROGRAM_REFERENCE_COUNT: {
            const cl_uint rc = atomic_load_explicit(&program->refcount, memory_order_relaxed);
            return garnet_cl_copy_info(&rc, sizeof(rc), param_value_size, param_value, param_value_size_ret);
        }
        case CL_PROGRAM_CONTEXT:
            return garnet_cl_copy_info(&program->context, sizeof(program->context), param_value_size, param_value,
                                       param_value_size_ret);
        case CL_PROGRAM_NUM_DEVICES:
            return garnet_cl_copy_info(&program->context->num_devices, sizeof(program->context->num_devices),
                                       param_value_size, param_value, param_value_size_ret);
        case CL_PROGRAM_DEVICES:
            return garnet_cl_copy_info(program->context->devices, program->context->num_devices * sizeof(cl_device_id),
                                       param_value_size, param_value, param_value_size_ret);
        case CL_PROGRAM_SOURCE: {
            const char *s = program->source ? program->source : "";
            return garnet_cl_copy_info(s, strlen(s) + 1u, param_value_size, param_value, param_value_size_ret);
        }
        case CL_PROGRAM_IL:
            return garnet_cl_copy_info(program->il_bytes, program->il_len, param_value_size, param_value,
                                       param_value_size_ret);
        case CL_PROGRAM_BINARY_SIZES: {
            size_t sizes[GARNET_CL_MAX_DEVICES];
            for (cl_uint i = 0u; i < program->context->num_devices; ++i) {
                sizes[i] = program->il_len;
            }
            return garnet_cl_copy_info(sizes, program->context->num_devices * sizeof(size_t), param_value_size,
                                       param_value, param_value_size_ret);
        }
        case CL_PROGRAM_BINARIES: {
            const size_t needed = program->context->num_devices * sizeof(unsigned char *);
            if (param_value_size_ret) *param_value_size_ret = needed;
            if (param_value) {
                if (param_value_size < needed) return CL_INVALID_VALUE;
                unsigned char **dsts = (unsigned char **)param_value;
                for (cl_uint i = 0u; i < program->context->num_devices; ++i) {
                    if (dsts[i] && program->il_bytes && program->il_len > 0u) {
                        memcpy(dsts[i], program->il_bytes, program->il_len);
                    }
                }
            }
            return CL_SUCCESS;
        }
        case CL_PROGRAM_NUM_KERNELS: {
            if (program->build_status != CL_BUILD_SUCCESS) return CL_INVALID_PROGRAM_EXECUTABLE;
            const size_t nk = program->spv.kernel_count;
            return garnet_cl_copy_info(&nk, sizeof(nk), param_value_size, param_value, param_value_size_ret);
        }
        case CL_PROGRAM_KERNEL_NAMES: {
            if (program->build_status != CL_BUILD_SUCCESS) return CL_INVALID_PROGRAM_EXECUTABLE;
            char names[GARNET_SPV_MAX_KERNELS * (GARNET_SPV_MAX_NAME + 1u)];
            names[0] = '\0';
            size_t pos = 0u;
            for (uint32_t i = 0u; i < program->spv.kernel_count; ++i) {
                const size_t nlen = strlen(program->spv.kernels[i].name);
                if (pos + nlen + 2u >= sizeof(names)) break;
                if (i > 0u) names[pos++] = ';';
                memcpy(names + pos, program->spv.kernels[i].name, nlen);
                pos += nlen;
            }
            names[pos] = '\0';
            return garnet_cl_copy_info(names, pos + 1u, param_value_size, param_value, param_value_size_ret);
        }
        case CL_PROGRAM_SCOPE_GLOBAL_CTORS_PRESENT:
        case CL_PROGRAM_SCOPE_GLOBAL_DTORS_PRESENT: {
            const cl_bool b = CL_FALSE;
            return garnet_cl_copy_info(&b, sizeof(b), param_value_size, param_value, param_value_size_ret);
        }
        default:
            return CL_INVALID_VALUE;
    }
}

cl_int clGetProgramBuildInfo(cl_program program, cl_device_id device, cl_program_build_info param_name,
                             size_t param_value_size, void *param_value, size_t *param_value_size_ret) {
    if (!garnet_cl_valid_program(program)) return CL_INVALID_PROGRAM;
    if (!garnet_cl_context_has_device(program->context, device)) return CL_INVALID_DEVICE;
    switch (param_name) {
        case CL_PROGRAM_BUILD_STATUS:
            return garnet_cl_copy_info(&program->build_status, sizeof(program->build_status), param_value_size,
                                       param_value, param_value_size_ret);
        case CL_PROGRAM_BUILD_OPTIONS: {
            const char *opts = program->build_options ? program->build_options : "";
            return garnet_cl_copy_info(opts, strlen(opts) + 1u, param_value_size, param_value, param_value_size_ret);
        }
        case CL_PROGRAM_BUILD_LOG:
            return garnet_cl_copy_info(program->build_log, strlen(program->build_log) + 1u, param_value_size,
                                       param_value, param_value_size_ret);
        case CL_PROGRAM_BINARY_TYPE:
            return garnet_cl_copy_info(&program->binary_type, sizeof(program->binary_type), param_value_size,
                                       param_value, param_value_size_ret);
        case CL_PROGRAM_BUILD_GLOBAL_VARIABLE_TOTAL_SIZE: {
            const size_t z = 0u;
            return garnet_cl_copy_info(&z, sizeof(z), param_value_size, param_value, param_value_size_ret);
        }
        default:
            return CL_INVALID_VALUE;
    }
}

/* Kernel API */

static void kernel_destroy_vk_pipeline(cl_kernel k) {
    if (!k || !k->program) return;
    garnet_vk_device *vk = garnet_cl_context_primary_vk(k->program->context);
    if (!vk) return;
    if (k->pipeline) vk->fn.destroy_pipeline(vk->device, k->pipeline, NULL);
    if (k->pipeline_layout) vk->fn.destroy_pipeline_layout(vk->device, k->pipeline_layout, NULL);
    for (uint32_t s = 0u; s < k->set_count; ++s) {
        if (k->desc_layouts[s]) vk->fn.destroy_descriptor_set_layout(vk->device, k->desc_layouts[s], NULL);
        k->desc_layouts[s] = VK_NULL_HANDLE;
    }
    k->set_count = 0u;
    k->pipeline = VK_NULL_HANDLE;
    k->pipeline_layout = VK_NULL_HANDLE;
}

static void kernel_release_bound_args(cl_kernel k) {
    for (uint32_t i = 0u; i < k->info.arg_count; ++i) {
        if (k->args[i].mem) {
            clReleaseMemObject(k->args[i].mem);
            k->args[i].mem = NULL;
        }
        if (k->args[i].sampler) {
            clReleaseSampler(k->args[i].sampler);
            k->args[i].sampler = NULL;
        }
    }
}

/* The caller holds program->lock, so no build replaces the module meanwhile. */
static cl_kernel create_kernel_locked(cl_program program, uint32_t idx, cl_int *errcode_ret) {
    struct _cl_kernel *k = (struct _cl_kernel *)calloc(1u, sizeof(*k));
    if (!k) {
        if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY;
        return NULL;
    }
    k->dispatch = &garnet_cl_icd_dispatch_table;
    k->magic = GARNET_MAGIC_KERNEL;
    atomic_init(&k->refcount, 1u);
    pthread_mutex_init(&k->lock, NULL);
    k->program = program;
    k->kernel_index = idx;
    k->info = program->spv.kernels[idx];
    clRetainProgram(program);
    program->live_kernels++;
    if (errcode_ret) *errcode_ret = CL_SUCCESS;
    return k;
}

cl_kernel clCreateKernel(cl_program program, const char *kernel_name, cl_int *errcode_ret) {
    if (!garnet_cl_valid_program(program)) {
        if (errcode_ret) *errcode_ret = CL_INVALID_PROGRAM;
        return NULL;
    }
    cl_kernel kernel = NULL;
    cl_int err = CL_INVALID_KERNEL_NAME;
    pthread_mutex_lock(&program->lock);
    if (program->build_status != CL_BUILD_SUCCESS || !program->spv_valid) {
        err = CL_INVALID_PROGRAM_EXECUTABLE;
    } else if (!kernel_name || kernel_name[0] == '\0') {
        err = CL_INVALID_VALUE;
    } else {
        for (uint32_t i = 0u; i < program->spv.kernel_count; ++i) {
            if (strcmp(program->spv.kernels[i].name, kernel_name) == 0) {
                kernel = create_kernel_locked(program, i, &err);
                break;
            }
        }
    }
    pthread_mutex_unlock(&program->lock);
    if (errcode_ret) *errcode_ret = err;
    return kernel;
}

cl_int clCreateKernelsInProgram(cl_program program, cl_uint num_kernels, cl_kernel *kernels, cl_uint *num_kernels_ret) {
    if (!garnet_cl_valid_program(program)) return CL_INVALID_PROGRAM;
    cl_int err = CL_SUCCESS;
    cl_uint made = 0u;
    pthread_mutex_lock(&program->lock);
    const cl_uint count = program->spv.kernel_count;
    if (program->build_status != CL_BUILD_SUCCESS || !program->spv_valid) {
        err = CL_INVALID_PROGRAM_EXECUTABLE;
    } else if (kernels && num_kernels < count) {
        err = CL_INVALID_VALUE;
    } else {
        if (num_kernels_ret) *num_kernels_ret = count;
        while (kernels && err == CL_SUCCESS && made < count) {
            kernels[made] = create_kernel_locked(program, made, &err);
            if (kernels[made]) made++;
        }
    }
    pthread_mutex_unlock(&program->lock);
    if (err != CL_SUCCESS) { /* releasing takes the lock */
        for (cl_uint j = 0u; j < made; ++j) clReleaseKernel(kernels[j]);
    }
    return err;
}

cl_kernel clCloneKernel(cl_kernel source_kernel, cl_int *errcode_ret) {
    if (!garnet_cl_valid_kernel(source_kernel)) {
        if (errcode_ret) *errcode_ret = CL_INVALID_KERNEL;
        return NULL;
    }
    cl_program program = source_kernel->program;
    pthread_mutex_lock(&program->lock);
    cl_kernel clone = create_kernel_locked(program, source_kernel->kernel_index, errcode_ret);
    pthread_mutex_unlock(&program->lock);
    if (!clone) return NULL;
    pthread_mutex_lock(&source_kernel->lock);
    for (uint32_t i = 0u; i < source_kernel->info.arg_count; ++i) {
        clone->args[i] = source_kernel->args[i];
        if (clone->args[i].mem) clRetainMemObject(clone->args[i].mem);
        if (clone->args[i].sampler) clRetainSampler(clone->args[i].sampler);
    }
    pthread_mutex_unlock(&source_kernel->lock);
    return clone;
}

cl_int clRetainKernel(cl_kernel kernel) {
    if (!garnet_cl_valid_kernel(kernel)) return CL_INVALID_KERNEL;
    atomic_fetch_add_explicit(&kernel->refcount, 1u, memory_order_relaxed);
    return CL_SUCCESS;
}

cl_int clReleaseKernel(cl_kernel kernel) {
    if (!garnet_cl_valid_kernel(kernel)) return CL_INVALID_KERNEL;
    if (atomic_fetch_sub_explicit(&kernel->refcount, 1u, memory_order_acq_rel) == 1u) {
        cl_program prog = kernel->program;
        kernel_destroy_vk_pipeline(kernel);
        kernel_release_bound_args(kernel);
        pthread_mutex_destroy(&kernel->lock);
        kernel->magic = 0u;
        free(kernel);
        pthread_mutex_lock(&prog->lock);
        prog->live_kernels--;
        pthread_mutex_unlock(&prog->lock);
        clReleaseProgram(prog);
    }
    return CL_SUCCESS;
}

cl_int clSetKernelArg(cl_kernel kernel, cl_uint arg_index, size_t arg_size, const void *arg_value) {
    if (!garnet_cl_valid_kernel(kernel)) return CL_INVALID_KERNEL;
    if (arg_index >= kernel->info.arg_count) return CL_INVALID_ARG_INDEX;

    const garnet_spv_arg *spec = &kernel->info.args[arg_index];
    garnet_vk_device *vk = garnet_cl_context_primary_vk(kernel->program->context);

    pthread_mutex_lock(&kernel->lock);
    garnet_cl_bound_arg *slot = &kernel->args[arg_index];

    switch (spec->kind) {
        case GARNET_SPV_ARG_BUFFER:
        case GARNET_SPV_ARG_UNIFORM_BUFFER: {
            if (arg_size != sizeof(cl_mem)) {
                pthread_mutex_unlock(&kernel->lock);
                return CL_INVALID_ARG_SIZE;
            }
            cl_mem m = NULL;
            if (arg_value) memcpy(&m, arg_value, sizeof(m));
            if (m) {
                if (!garnet_cl_valid_mem(m) || m->is_image || m->context != kernel->program->context) {
                    pthread_mutex_unlock(&kernel->lock);
                    return CL_INVALID_MEM_OBJECT;
                }
                clRetainMemObject(m);
            }
            if (slot->mem) clReleaseMemObject(slot->mem);
            slot->mem = m;
            slot->is_set = true;
            break;
        }
        case GARNET_SPV_ARG_IMAGE: {
            if (arg_size != sizeof(cl_mem) || !arg_value) {
                pthread_mutex_unlock(&kernel->lock);
                return arg_size != sizeof(cl_mem) ? CL_INVALID_ARG_SIZE : CL_INVALID_ARG_VALUE;
            }
            cl_mem m = NULL;
            memcpy(&m, arg_value, sizeof(m));
            if (!garnet_cl_valid_mem(m) || !m->is_image || m->context != kernel->program->context) {
                pthread_mutex_unlock(&kernel->lock);
                return CL_INVALID_MEM_OBJECT;
            }
            clRetainMemObject(m);
            if (slot->mem) clReleaseMemObject(slot->mem);
            slot->mem = m;
            slot->is_set = true;
            break;
        }
        case GARNET_SPV_ARG_SAMPLER: {
            if (arg_size != sizeof(cl_sampler) || !arg_value) {
                pthread_mutex_unlock(&kernel->lock);
                return arg_size != sizeof(cl_sampler) ? CL_INVALID_ARG_SIZE : CL_INVALID_ARG_VALUE;
            }
            cl_sampler s = NULL;
            memcpy(&s, arg_value, sizeof(s));
            if (!garnet_cl_valid_sampler(s) || s->context != kernel->program->context) {
                pthread_mutex_unlock(&kernel->lock);
                return CL_INVALID_SAMPLER;
            }
            clRetainSampler(s);
            if (slot->sampler) clReleaseSampler(slot->sampler);
            slot->sampler = s;
            slot->is_set = true;
            break;
        }
        case GARNET_SPV_ARG_SCALAR: {
            if (!arg_value) {
                pthread_mutex_unlock(&kernel->lock);
                return CL_INVALID_ARG_VALUE;
            }
            /* a 3-component vector is passed as four components; the module may keep only three */
            const bool padded_vec3 = spec->size_bytes % 3u == 0u && arg_size == (size_t)spec->size_bytes / 3u * 4u;
            if ((arg_size != spec->size_bytes && !padded_vec3) || spec->size_bytes > sizeof(slot->scalar)) {
                pthread_mutex_unlock(&kernel->lock);
                return CL_INVALID_ARG_SIZE;
            }
            memcpy(slot->scalar, arg_value, spec->size_bytes);
            slot->scalar_size = spec->size_bytes;
            slot->is_set = true;
            break;
        }
        case GARNET_SPV_ARG_LOCAL_MEM: {
            if (arg_value != NULL) {
                pthread_mutex_unlock(&kernel->lock);
                return CL_INVALID_ARG_VALUE;
            }
            if (arg_size == 0u || (vk && (uint64_t)arg_size > vk->local_mem_size)) {
                pthread_mutex_unlock(&kernel->lock);
                return CL_INVALID_ARG_SIZE;
            }
            slot->local_size = arg_size;
            slot->is_set = true;
            break;
        }
        case GARNET_SPV_ARG_UNUSED: {
            /* nothing is known about it, and nothing reads it */
            if (arg_size == 0u) {
                pthread_mutex_unlock(&kernel->lock);
                return CL_INVALID_ARG_SIZE;
            }
            slot->is_set = true;
            break;
        }
    }

    pthread_mutex_unlock(&kernel->lock);
    return CL_SUCCESS;
}

cl_int clGetKernelInfo(cl_kernel kernel, cl_kernel_info param_name, size_t param_value_size, void *param_value,
                       size_t *param_value_size_ret) {
    if (!garnet_cl_valid_kernel(kernel)) return CL_INVALID_KERNEL;
    switch (param_name) {
        case CL_KERNEL_FUNCTION_NAME:
            return garnet_cl_copy_info(kernel->info.name, strlen(kernel->info.name) + 1u, param_value_size, param_value,
                                       param_value_size_ret);
        case CL_KERNEL_NUM_ARGS: {
            const cl_uint n = kernel->info.arg_count;
            return garnet_cl_copy_info(&n, sizeof(n), param_value_size, param_value, param_value_size_ret);
        }
        case CL_KERNEL_REFERENCE_COUNT: {
            const cl_uint rc = atomic_load_explicit(&kernel->refcount, memory_order_relaxed);
            return garnet_cl_copy_info(&rc, sizeof(rc), param_value_size, param_value, param_value_size_ret);
        }
        case CL_KERNEL_CONTEXT:
            return garnet_cl_copy_info(&kernel->program->context, sizeof(kernel->program->context), param_value_size,
                                       param_value, param_value_size_ret);
        case CL_KERNEL_PROGRAM:
            return garnet_cl_copy_info(&kernel->program, sizeof(kernel->program), param_value_size, param_value,
                                       param_value_size_ret);
        case CL_KERNEL_ATTRIBUTES: {
            static const char empty[] = "";
            return garnet_cl_copy_info(empty, sizeof(empty), param_value_size, param_value, param_value_size_ret);
        }
        default:
            return CL_INVALID_VALUE;
    }
}

cl_int clGetKernelArgInfo(cl_kernel kernel, cl_uint arg_indx, cl_kernel_arg_info param_name, size_t param_value_size,
                          void *param_value, size_t *param_value_size_ret) {
    if (!garnet_cl_valid_kernel(kernel)) return CL_INVALID_KERNEL;
    if (arg_indx >= kernel->info.arg_count) return CL_INVALID_ARG_INDEX;
    const garnet_spv_arg *spec = &kernel->info.args[arg_indx];

    switch (param_name) {
        case CL_KERNEL_ARG_ADDRESS_QUALIFIER: {
            cl_kernel_arg_address_qualifier q = CL_KERNEL_ARG_ADDRESS_PRIVATE;
            if (spec->kind == GARNET_SPV_ARG_BUFFER || spec->kind == GARNET_SPV_ARG_IMAGE) {
                q = CL_KERNEL_ARG_ADDRESS_GLOBAL;
            } else if (spec->kind == GARNET_SPV_ARG_UNIFORM_BUFFER) {
                q = CL_KERNEL_ARG_ADDRESS_CONSTANT;
            } else if (spec->kind == GARNET_SPV_ARG_LOCAL_MEM) {
                q = CL_KERNEL_ARG_ADDRESS_LOCAL;
            }
            return garnet_cl_copy_info(&q, sizeof(q), param_value_size, param_value, param_value_size_ret);
        }
        case CL_KERNEL_ARG_ACCESS_QUALIFIER: {
            const cl_kernel_arg_access_qualifier q = spec->kind != GARNET_SPV_ARG_IMAGE ? CL_KERNEL_ARG_ACCESS_NONE
                                                     : spec->sampled ? CL_KERNEL_ARG_ACCESS_READ_ONLY
                                                                     : CL_KERNEL_ARG_ACCESS_READ_WRITE;
            return garnet_cl_copy_info(&q, sizeof(q), param_value_size, param_value, param_value_size_ret);
        }
        case CL_KERNEL_ARG_TYPE_QUALIFIER: {
            const cl_kernel_arg_type_qualifier q = CL_KERNEL_ARG_TYPE_NONE;
            return garnet_cl_copy_info(&q, sizeof(q), param_value_size, param_value, param_value_size_ret);
        }
        case CL_KERNEL_ARG_TYPE_NAME: {
            const char *tname = "scalar";
            if (spec->kind == GARNET_SPV_ARG_BUFFER || spec->kind == GARNET_SPV_ARG_UNIFORM_BUFFER) {
                tname = "void*";
            } else if (spec->kind == GARNET_SPV_ARG_IMAGE) {
                tname = "image_t";
            } else if (spec->kind == GARNET_SPV_ARG_SAMPLER) {
                tname = "sampler_t";
            } else if (spec->kind == GARNET_SPV_ARG_LOCAL_MEM) {
                tname = "local*";
            }
            return garnet_cl_copy_info(tname, strlen(tname) + 1u, param_value_size, param_value, param_value_size_ret);
        }
        case CL_KERNEL_ARG_NAME: {
            const char *nm = spec->name[0] ? spec->name : "arg";
            return garnet_cl_copy_info(nm, strlen(nm) + 1u, param_value_size, param_value, param_value_size_ret);
        }
        default:
            return CL_INVALID_VALUE;
    }
}

static void spec_set_put(garnet_cl_spec_set *set, uint32_t id, const void *value, size_t size) {
    uint32_t i = 0u;
    while (i < set->count && set->entries[i].constantID != id) i++;
    if (i == GARNET_CL_MAX_SPEC_ENTRIES || size > 8u) return;
    if (i == set->count) set->count++;
    set->entries[i].constantID = id;
    set->entries[i].offset = i * 8u;
    set->entries[i].size = size;
    memset(set->data + i * 8u, 0, 8u);
    memcpy(set->data + i * 8u, value, size);
}

static void spec_set_put_u32(garnet_cl_spec_set *set, uint32_t id, size_t value) {
    const uint32_t v = (uint32_t)value;
    spec_set_put(set, id, &v, sizeof(v));
}

/* The work-group size the kernel insists on in dimension d, or 0 if the dispatch may choose. A
 * size constant the application specialised itself counts as required. */
static size_t required_local_size(cl_kernel kernel, uint32_t d) {
    if (kernel->info.has_reqd_size) return kernel->info.reqd_size[d];
    if (!kernel->info.has_local_size) return 0u;
    if (!kernel->info.local_is_spec[d]) return kernel->info.local_size[d];
    for (uint32_t i = 0u; i < kernel->program->spec_override_count; ++i) {
        const garnet_cl_spec_override *ov = &kernel->program->spec_overrides[i];
        if (ov->set && ov->spec_id == kernel->info.local_spec_id[d] && ov->size_bytes == sizeof(uint32_t)) {
            uint32_t v = 0u;
            memcpy(&v, ov->value, sizeof(v));
            return v;
        }
    }
    return 0u;
}

cl_int clGetKernelWorkGroupInfo(cl_kernel kernel, cl_device_id device, cl_kernel_work_group_info param_name,
                                size_t param_value_size, void *param_value, size_t *param_value_size_ret) {
    if (!garnet_cl_valid_kernel(kernel)) return CL_INVALID_KERNEL;
    if (!device) {
        if (kernel->program->context->num_devices != 1u) return CL_INVALID_DEVICE;
        device = kernel->program->context->devices[0];
    }
    if (!garnet_cl_context_has_device(kernel->program->context, device)) return CL_INVALID_DEVICE;
    const garnet_vk_device *vk = device->vk;

    switch (param_name) {
        case CL_KERNEL_WORK_GROUP_SIZE: {
            const size_t wg = vk->max_work_group_size;
            return garnet_cl_copy_info(&wg, sizeof(wg), param_value_size, param_value, param_value_size_ret);
        }
        case CL_KERNEL_COMPILE_WORK_GROUP_SIZE: {
            size_t cwg[3] = { required_local_size(kernel, 0u), required_local_size(kernel, 1u),
                              required_local_size(kernel, 2u) };
            if (!cwg[0] || !cwg[1] || !cwg[2]) memset(cwg, 0, sizeof(cwg));
            return garnet_cl_copy_info(cwg, sizeof(cwg), param_value_size, param_value, param_value_size_ret);
        }
        case CL_KERNEL_LOCAL_MEM_SIZE: {
            cl_ulong local_bytes = kernel->info.static_local_bytes;
            pthread_mutex_lock(&kernel->lock);
            for (uint32_t i = 0u; i < kernel->info.arg_count; ++i) {
                if (kernel->info.args[i].kind == GARNET_SPV_ARG_LOCAL_MEM) {
                    local_bytes += kernel->args[i].is_set ? kernel->args[i].local_size : kernel->info.args[i].size_bytes;
                }
            }
            pthread_mutex_unlock(&kernel->lock);
            return garnet_cl_copy_info(&local_bytes, sizeof(local_bytes), param_value_size, param_value,
                                       param_value_size_ret);
        }
        case CL_KERNEL_PREFERRED_WORK_GROUP_SIZE_MULTIPLE: {
            const size_t mult = vk->subgroup_size > 0u ? vk->subgroup_size : 32u;
            return garnet_cl_copy_info(&mult, sizeof(mult), param_value_size, param_value, param_value_size_ret);
        }
        case CL_KERNEL_PRIVATE_MEM_SIZE: {
            const cl_ulong p = 0u;
            return garnet_cl_copy_info(&p, sizeof(p), param_value_size, param_value, param_value_size_ret);
        }
        default:
            return CL_INVALID_VALUE;
    }
}

cl_int clGetKernelSubGroupInfo(cl_kernel kernel, cl_device_id device, cl_kernel_sub_group_info param_name,
                               size_t input_value_size, const void *input_value, size_t param_value_size,
                               void *param_value, size_t *param_value_size_ret) {
    if (!garnet_cl_valid_kernel(kernel)) return CL_INVALID_KERNEL;
    if (!device) device = kernel->program->context->devices[0];
    if (!garnet_cl_context_has_device(kernel->program->context, device)) return CL_INVALID_DEVICE;
    const garnet_vk_device *vk = device->vk;
    const size_t sg = vk->subgroup_size > 0u ? vk->subgroup_size : 32u;

    switch (param_name) {
        case CL_KERNEL_MAX_SUB_GROUP_SIZE_FOR_NDRANGE:
            if (!input_value || input_value_size == 0u || (input_value_size % sizeof(size_t)) != 0u) {
                return CL_INVALID_VALUE;
            }
            return garnet_cl_copy_info(&sg, sizeof(sg), param_value_size, param_value, param_value_size_ret);
        case CL_KERNEL_SUB_GROUP_COUNT_FOR_NDRANGE: {
            if (!input_value || input_value_size == 0u || (input_value_size % sizeof(size_t)) != 0u) {
                return CL_INVALID_VALUE;
            }
            const size_t dims = input_value_size / sizeof(size_t);
            const size_t *lws = (const size_t *)input_value;
            size_t total = 1u;
            for (size_t i = 0u; i < dims; ++i) total *= lws[i];
            const size_t cnt = (total + sg - 1u) / sg;
            return garnet_cl_copy_info(&cnt, sizeof(cnt), param_value_size, param_value, param_value_size_ret);
        }
        case CL_KERNEL_MAX_NUM_SUB_GROUPS: {
            const size_t max_sg = vk->max_work_group_size / sg;
            return garnet_cl_copy_info(&max_sg, sizeof(max_sg), param_value_size, param_value, param_value_size_ret);
        }
        case CL_KERNEL_COMPILE_NUM_SUB_GROUPS: {
            const size_t z = 0u;
            return garnet_cl_copy_info(&z, sizeof(z), param_value_size, param_value, param_value_size_ret);
        }
        default:
            return CL_INVALID_VALUE;
    }
}

/* Compute pipeline compilation & NDRange dispatch */

static VkDescriptorType map_spv_arg_vk_desc(const garnet_spv_arg *a) {
    switch (a->kind) {
        case GARNET_SPV_ARG_UNIFORM_BUFFER:
            return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        case GARNET_SPV_ARG_IMAGE:
            return a->sampled ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        case GARNET_SPV_ARG_SAMPLER:
            return VK_DESCRIPTOR_TYPE_SAMPLER;
        case GARNET_SPV_ARG_SCALAR:
            return a->pod == GARNET_SPV_POD_UNIFORM ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                                                    : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        case GARNET_SPV_ARG_BUFFER:
        default:
            return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    }
}

/* True for the first argument of a descriptor; plain values packed into one buffer share it. */
static bool arg_opens_descriptor(const garnet_spv_kernel *info, uint32_t index) {
    const garnet_spv_arg *a = &info->args[index];
    if (!garnet_spv_arg_uses_descriptor(a)) return false;
    for (uint32_t j = 0u; j < index; ++j) {
        const garnet_spv_arg *b = &info->args[j];
        if (garnet_spv_arg_uses_descriptor(b) && b->descriptor_set == a->descriptor_set && b->binding == a->binding) {
            return false;
        }
    }
    return true;
}

static bool ensure_kernel_pipeline(cl_kernel kernel, garnet_vk_device *vk, const garnet_cl_spec_set *spec) {
    if (kernel->pipeline && memcmp(&kernel->pipeline_spec, spec, sizeof(*spec)) == 0) return true;
    kernel_destroy_vk_pipeline(kernel); /* dispatches are synchronous, so it is idle */
    if (!kernel->program->shader_module) return false;

    const uint32_t set_count = kernel->info.descriptor_count ? kernel->info.max_descriptor_set + 1u : 0u;
    if (set_count > GARNET_SPV_MAX_SETS) return false;
    for (uint32_t s = 0u; s < set_count; ++s) { /* a set the kernel skips gets an empty layout */
        VkDescriptorSetLayoutBinding dsl_bindings[GARNET_SPV_MAX_ARGS];
        uint32_t binding_count = 0u;
        for (uint32_t i = 0u; i < kernel->info.arg_count; ++i) {
            const garnet_spv_arg *a = &kernel->info.args[i];
            if (!arg_opens_descriptor(&kernel->info, i) || a->descriptor_set != s) continue;
            memset(&dsl_bindings[binding_count], 0, sizeof(dsl_bindings[binding_count]));
            dsl_bindings[binding_count].binding = a->binding;
            dsl_bindings[binding_count].descriptorType = map_spv_arg_vk_desc(a);
            dsl_bindings[binding_count].descriptorCount = 1u;
            dsl_bindings[binding_count].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            binding_count++;
        }
        const garnet_spv_module *spv = &kernel->program->spv;
        for (uint32_t i = 0u; i < spv->literal_sampler_count; ++i) {
            if (spv->literal_samplers[i].descriptor_set != s) continue;
            memset(&dsl_bindings[binding_count], 0, sizeof(dsl_bindings[binding_count]));
            dsl_bindings[binding_count].binding = spv->literal_samplers[i].binding;
            dsl_bindings[binding_count].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
            dsl_bindings[binding_count].descriptorCount = 1u;
            dsl_bindings[binding_count].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            binding_count++;
        }
        VkDescriptorSetLayoutCreateInfo dslci;
        memset(&dslci, 0, sizeof(dslci));
        dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dslci.bindingCount = binding_count;
        dslci.pBindings = dsl_bindings;
        kernel->set_count = s + 1u;
        if (vk->fn.create_descriptor_set_layout(vk->device, &dslci, NULL, &kernel->desc_layouts[s]) != VK_SUCCESS) {
            kernel_destroy_vk_pipeline(kernel);
            return false;
        }
    }

    VkPushConstantRange pcr;
    memset(&pcr, 0, sizeof(pcr));
    pcr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pcr.offset = 0u;
    pcr.size = kernel->info.push_constant_size;

    VkPipelineLayoutCreateInfo plci;
    memset(&plci, 0, sizeof(plci));
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    if (kernel->set_count > 0u) {
        plci.setLayoutCount = kernel->set_count;
        plci.pSetLayouts = kernel->desc_layouts;
    }
    if (pcr.size > 0u) {
        plci.pushConstantRangeCount = 1u;
        plci.pPushConstantRanges = &pcr;
    }
    if (vk->fn.create_pipeline_layout(vk->device, &plci, NULL, &kernel->pipeline_layout) != VK_SUCCESS) {
        kernel_destroy_vk_pipeline(kernel);
        return false;
    }

    VkSpecializationInfo spec_info;
    memset(&spec_info, 0, sizeof(spec_info));
    spec_info.mapEntryCount = spec->count;
    spec_info.pMapEntries = spec->entries;
    spec_info.dataSize = (size_t)spec->count * 8u;
    spec_info.pData = spec->data;

    VkComputePipelineCreateInfo cpci;
    memset(&cpci, 0, sizeof(cpci));
    cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = kernel->program->shader_module;
    cpci.stage.pName = kernel->info.name;
    if (spec->count > 0u) cpci.stage.pSpecializationInfo = &spec_info;
    cpci.layout = kernel->pipeline_layout;

    if (vk->fn.create_compute_pipelines(vk->device, VK_NULL_HANDLE, 1u, &cpci, NULL, &kernel->pipeline) != VK_SUCCESS) {
        kernel_destroy_vk_pipeline(kernel);
        return false;
    }
    memcpy(&kernel->pipeline_spec, spec, sizeof(*spec));
    return true;
}

static size_t pick_auto_local_dim(size_t global_dim, size_t max_dim, size_t remaining_wg) {
    size_t cap = max_dim < remaining_wg ? max_dim : remaining_wg;
    if (cap > global_dim) cap = global_dim;
    if (cap == 0u) return 1u;
    for (size_t d = cap; d >= 1u; --d) {
        if ((global_dim % d) == 0u) return d;
    }
    return 1u;
}

/* Plain arguments the module keeps in a buffer: one buffer per descriptor, filled for this dispatch.
 * The caller destroys the `*pod_count` buffers, also on failure. */
static bool build_pod_buffers(cl_kernel kernel, garnet_vk_device *vk, garnet_vk_buffer *pods, uint32_t *pod_count,
                              garnet_vk_desc_binding *bindings, uint32_t *binding_count) {
    const garnet_spv_kernel *info = &kernel->info;
    for (uint32_t first = 0u; first < info->arg_count; ++first) {
        const garnet_spv_arg *a = &info->args[first];
        if (a->kind != GARNET_SPV_ARG_SCALAR || !arg_opens_descriptor(info, first)) continue;
        size_t size = 0u;
        for (uint32_t i = first; i < info->arg_count; ++i) {
            const garnet_spv_arg *b = &info->args[i];
            if (!garnet_spv_arg_uses_descriptor(b) || b->descriptor_set != a->descriptor_set || b->binding != a->binding) {
                continue;
            }
            if ((size_t)b->push_offset + b->size_bytes > size) size = (size_t)b->push_offset + b->size_bytes;
        }
        size = (size + 15u) & ~(size_t)15u; /* covers the block's tail padding */
        uint8_t *data = (uint8_t *)calloc(1u, size);
        if (!data) return false;
        for (uint32_t i = first; i < info->arg_count; ++i) {
            const garnet_spv_arg *b = &info->args[i];
            if (!garnet_spv_arg_uses_descriptor(b) || b->descriptor_set != a->descriptor_set || b->binding != a->binding) {
                continue;
            }
            memcpy(data + b->push_offset, kernel->args[i].scalar, b->size_bytes);
        }
        garnet_vk_buffer *pod = &pods[*pod_count];
        const bool made = garnet_vk_buffer_create(vk, size, true, pod);
        if (made) (*pod_count)++;
        const bool filled = made && garnet_vk_buffer_write(vk, pod, 0u, size, data, false, NULL);
        free(data);
        if (!filled) return false;
        garnet_vk_desc_binding *out = &bindings[(*binding_count)++];
        memset(out, 0, sizeof(*out));
        out->set = a->descriptor_set;
        out->binding = a->binding;
        out->type = map_spv_arg_vk_desc(a);
        out->buffer = pod->buffer;
        out->range = size;
    }
    return true;
}

cl_int clEnqueueNDRangeKernel(cl_command_queue command_queue, cl_kernel kernel, cl_uint work_dim,
                              const size_t *global_work_offset, const size_t *global_work_size,
                              const size_t *local_work_size, cl_uint num_events_in_wait_list,
                              const cl_event *event_wait_list, cl_event *event) {
    if (!garnet_cl_valid_queue(command_queue)) return CL_INVALID_COMMAND_QUEUE;
    if (!garnet_cl_valid_kernel(kernel)) return CL_INVALID_KERNEL;
    if (kernel->program->context != command_queue->context) return CL_INVALID_CONTEXT;
    if (work_dim < 1u || work_dim > 3u) return CL_INVALID_WORK_DIMENSION;

    garnet_vk_device *vk = command_queue->device->vk;
    size_t gws[3] = { 1u, 1u, 1u };
    size_t lws[3] = { 1u, 1u, 1u };
    size_t offset[3] = { 0u, 0u, 0u };
    bool empty = false; /* a NULL or zero global size runs no work-items */

    for (cl_uint d = 0u; d < work_dim; ++d) {
        gws[d] = global_work_size ? global_work_size[d] : 0u;
        if (gws[d] == 0u) empty = true;
        offset[d] = global_work_offset ? global_work_offset[d] : 0u;
        if (offset[d] > SIZE_MAX - gws[d]) return CL_INVALID_GLOBAL_OFFSET;
    }

    const garnet_spv_ndrange *nd = &kernel->info.ndrange;
    const uint32_t offset_push_size = nd->push[GARNET_SPV_PUSH_GLOBAL_OFFSET].size;
    const uint32_t region_push_size = nd->push[GARNET_SPV_PUSH_REGION_OFFSET].size;
    for (cl_uint d = 0u; d < work_dim; ++d) {
        if (offset[d] != 0u) {
            /* get_global_id() would silently start at 0 in a module that cannot be told. */
            if (nd->uses_global_id && !offset_push_size && !region_push_size && !nd->has_spec_global_offset) {
                return CL_INVALID_GLOBAL_OFFSET;
            }
            if (offset[d] > UINT32_MAX &&
                (nd->has_spec_global_offset || offset_push_size == 12u || region_push_size == 12u)) {
                return CL_INVALID_GLOBAL_OFFSET;
            }
        }
        if (gws[d] > UINT32_MAX && nd->push[GARNET_SPV_PUSH_GLOBAL_SIZE].size == 12u) {
            return CL_INVALID_GLOBAL_WORK_SIZE;
        }
    }

    size_t required[3];
    for (cl_uint d = 0u; d < 3u; ++d) {
        required[d] = required_local_size(kernel, d);
        /* A dimension the range does not have holds one work-item per group. */
        if (d >= work_dim && required[d] > 1u) return CL_INVALID_WORK_GROUP_SIZE;
    }

    size_t total_wg = 1u;
    if (local_work_size) {
        for (cl_uint d = 0u; d < work_dim; ++d) {
            if (local_work_size[d] == 0u) return CL_INVALID_WORK_GROUP_SIZE;
            if (local_work_size[d] > vk->max_work_item_sizes[d]) return CL_INVALID_WORK_ITEM_SIZE;
            if (required[d] && local_work_size[d] != required[d]) return CL_INVALID_WORK_GROUP_SIZE;
            if (total_wg > SIZE_MAX / local_work_size[d]) return CL_INVALID_WORK_GROUP_SIZE;
            total_wg *= local_work_size[d];
            if ((gws[d] % local_work_size[d]) != 0u) return CL_INVALID_WORK_GROUP_SIZE;
            lws[d] = local_work_size[d];
        }
    } else {
        for (cl_uint d = 0u; d < work_dim; ++d) {
            if (!required[d]) continue;
            /* A range the module's size does not divide would run work-items that do not exist. */
            if (gws[d] % required[d] != 0u) return CL_INVALID_WORK_GROUP_SIZE;
            if (required[d] > vk->max_work_item_sizes[d] || total_wg > vk->max_work_group_size) {
                return CL_INVALID_WORK_GROUP_SIZE;
            }
            lws[d] = required[d];
            total_wg *= required[d];
        }
        for (cl_uint d = 0u; d < work_dim; ++d) {
            if (required[d]) continue;
            const size_t room = vk->max_work_group_size / total_wg;
            lws[d] = pick_auto_local_dim(gws[d], vk->max_work_item_sizes[d], room);
            total_wg *= lws[d];
        }
    }
    if (total_wg > vk->max_work_group_size) return CL_INVALID_WORK_GROUP_SIZE;

    uint32_t groups[3] = { 1u, 1u, 1u };
    for (cl_uint d = 0u; d < work_dim; ++d) {
        const size_t g = (gws[d] + lws[d] - 1u) / lws[d];
        if ((g == 0u && !empty) || g > UINT32_MAX) return CL_INVALID_GLOBAL_WORK_SIZE;
        groups[d] = (uint32_t)g;
    }

    /* A range with more groups than one dispatch takes runs in parts. Each part restarts the
     * GlobalInvocationId and WorkgroupId built-ins, so the module has to accept region offsets for the
     * ones it reads, and NumWorkgroups would describe the part alone. */
    uint64_t parts = 1u;
    for (cl_uint d = 0u; d < 3u && !empty; ++d) {
        const uint32_t limit = vk->max_work_group_count[d];
        if (groups[d] <= limit) continue;
        if (nd->uses_num_workgroups || (nd->uses_global_id && !region_push_size) ||
            (nd->uses_workgroup_id && !nd->push[GARNET_SPV_PUSH_REGION_GROUP_OFFSET].size) ||
            (region_push_size == 12u && gws[d] > UINT32_MAX)) {
            return CL_INVALID_GLOBAL_WORK_SIZE;
        }
        parts *= ((uint64_t)groups[d] + limit - 1u) / limit;
        if (parts > GARNET_CL_MAX_DISPATCH_PARTS) return CL_OUT_OF_RESOURCES;
    }

    const cl_ulong q_ns = garnet_cl_monotonic_ns();
    const cl_int werr = garnet_cl_wait_event_list(command_queue->context, num_events_in_wait_list, event_wait_list);
    if (werr != CL_SUCCESS) return werr;

    pthread_mutex_lock(&kernel->lock);

    /* Verify all required kernel arguments are bound and prepare descriptors + push constants */
    garnet_vk_desc_binding bindings[GARNET_SPV_MAX_ARGS];
    uint32_t binding_count = 0u;
    uint8_t push_buf[GARNET_CL_MAX_PUSH_BYTES];
    memset(push_buf, 0, sizeof(push_buf));
    const uint32_t push_size = kernel->info.push_constant_size;
    if (push_size > sizeof(push_buf)) {
        pthread_mutex_unlock(&kernel->lock);
        return CL_OUT_OF_RESOURCES;
    }

    for (uint32_t i = 0u; i < kernel->info.arg_count; ++i) {
        const garnet_spv_arg *spec = &kernel->info.args[i];
        const garnet_cl_bound_arg *bound = &kernel->args[i];
        if (!bound->is_set) {
            pthread_mutex_unlock(&kernel->lock);
            return CL_INVALID_KERNEL_ARGS;
        }
        if (spec->kind == GARNET_SPV_ARG_SCALAR && spec->pod == GARNET_SPV_POD_PUSH) {
            if (spec->push_offset + spec->size_bytes > push_size) {
                pthread_mutex_unlock(&kernel->lock);
                return CL_INVALID_KERNEL_ARGS;
            }
            memcpy(push_buf + spec->push_offset, bound->scalar, spec->size_bytes);
        } else if (spec->kind == GARNET_SPV_ARG_BUFFER || spec->kind == GARNET_SPV_ARG_UNIFORM_BUFFER) {
            const garnet_vk_buffer *target = &vk->null_buffer;
            uint64_t target_offset = 0u;
            uint64_t target_size = vk->null_buffer.size;
            if (bound->mem) {
                target = &(bound->mem->parent ? bound->mem->parent : bound->mem)->vk_buf;
                target_offset = bound->mem->offset;
                target_size = bound->mem->size;
            }
            if (!target->buffer) {
                pthread_mutex_unlock(&kernel->lock);
                return CL_OUT_OF_RESOURCES;
            }
            bindings[binding_count].set = spec->descriptor_set;
            bindings[binding_count].binding = spec->binding;
            bindings[binding_count].type = map_spv_arg_vk_desc(spec);
            bindings[binding_count].buffer = target->buffer;
            bindings[binding_count].offset = target_offset;
            bindings[binding_count].range = target_size;
            bindings[binding_count].image_view = VK_NULL_HANDLE;
            bindings[binding_count].sampler = VK_NULL_HANDLE;
            binding_count++;
        } else if (spec->kind == GARNET_SPV_ARG_IMAGE) {
            if (!bound->mem || !bound->mem->is_image) {
                pthread_mutex_unlock(&kernel->lock);
                return CL_INVALID_KERNEL_ARGS;
            }
            bindings[binding_count].set = spec->descriptor_set;
            bindings[binding_count].binding = spec->binding;
            bindings[binding_count].type = map_spv_arg_vk_desc(spec);
            bindings[binding_count].buffer = VK_NULL_HANDLE;
            bindings[binding_count].offset = 0u;
            bindings[binding_count].range = 0u;
            bindings[binding_count].image_view = bound->mem->vk_img.view;
            bindings[binding_count].sampler = VK_NULL_HANDLE;
            binding_count++;
        } else if (spec->kind == GARNET_SPV_ARG_SAMPLER) {
            if (!bound->sampler) {
                pthread_mutex_unlock(&kernel->lock);
                return CL_INVALID_KERNEL_ARGS;
            }
            bindings[binding_count].set = spec->descriptor_set;
            bindings[binding_count].binding = spec->binding;
            bindings[binding_count].type = VK_DESCRIPTOR_TYPE_SAMPLER;
            bindings[binding_count].buffer = VK_NULL_HANDLE;
            bindings[binding_count].offset = 0u;
            bindings[binding_count].range = 0u;
            bindings[binding_count].image_view = VK_NULL_HANDLE;
            bindings[binding_count].sampler = bound->sampler->vk_sampler;
            binding_count++;
        }
    }

    const garnet_spv_module *module = &kernel->program->spv;
    for (uint32_t i = 0u; i < module->literal_sampler_count; ++i) {
        garnet_vk_desc_binding *literal = &bindings[binding_count++];
        memset(literal, 0, sizeof(*literal));
        literal->set = module->literal_samplers[i].descriptor_set;
        literal->binding = module->literal_samplers[i].binding;
        literal->type = VK_DESCRIPTOR_TYPE_SAMPLER;
        literal->sampler = kernel->program->literal_samplers[i];
    }

    size_t group_count[3] = { groups[0], groups[1], groups[2] };
    garnet_spv_put_ndrange(nd, GARNET_SPV_PUSH_GLOBAL_OFFSET, offset, push_buf);
    garnet_spv_put_ndrange(nd, GARNET_SPV_PUSH_ENQUEUED_LOCAL_SIZE, lws, push_buf);
    garnet_spv_put_ndrange(nd, GARNET_SPV_PUSH_GLOBAL_SIZE, gws, push_buf);
    garnet_spv_put_ndrange(nd, GARNET_SPV_PUSH_NUM_WORKGROUPS, group_count, push_buf);

    if (empty) {
        pthread_mutex_unlock(&kernel->lock);
        if (event) {
            *event = garnet_cl_event_create_completed(command_queue, CL_COMMAND_NDRANGE_KERNEL, q_ns,
                                                      garnet_cl_monotonic_ns(), NULL);
            if (!*event) return CL_OUT_OF_HOST_MEMORY;
        }
        return CL_SUCCESS;
    }

    garnet_cl_spec_set spec_set;
    memset(&spec_set, 0, sizeof(spec_set));
    for (uint32_t i = 0u; i < kernel->program->spec_override_count; ++i) {
        const garnet_cl_spec_override *ov = &kernel->program->spec_overrides[i];
        if (ov->set) spec_set_put(&spec_set, ov->spec_id, ov->value, ov->size_bytes);
    }
    for (uint32_t d = 0u; d < 3u; ++d) {
        if (kernel->info.local_is_spec[d]) spec_set_put_u32(&spec_set, kernel->info.local_spec_id[d], lws[d]);
    }

    for (uint32_t d = 0u; d < 3u && nd->has_spec_global_offset; ++d) {
        spec_set_put_u32(&spec_set, nd->spec_global_offset[d], offset[d]);
    }
    if (nd->has_spec_work_dim) spec_set_put_u32(&spec_set, nd->spec_work_dim, work_dim);

    uint64_t local_arg_bytes = 0u;
    for (uint32_t i = 0u; i < kernel->info.arg_count; ++i) {
        const garnet_spv_arg *a = &kernel->info.args[i];
        if (a->kind != GARNET_SPV_ARG_LOCAL_MEM) continue;
        /* clSetKernelArg bounded each size by the device limit, so this cannot wrap. */
        const uint64_t length = a->elem_bytes ? (kernel->args[i].local_size + a->elem_bytes - 1u) / a->elem_bytes : 0u;
        local_arg_bytes += length * a->elem_bytes;
        if (length == 0u || local_arg_bytes > vk->local_mem_size) {
            pthread_mutex_unlock(&kernel->lock);
            return CL_OUT_OF_RESOURCES;
        }
        spec_set_put_u32(&spec_set, a->spec_id, (size_t)length);
    }

    if (!ensure_kernel_pipeline(kernel, vk, &spec_set)) {
        pthread_mutex_unlock(&kernel->lock);
        return CL_OUT_OF_RESOURCES;
    }

    garnet_vk_buffer pods[GARNET_SPV_MAX_ARGS];
    uint32_t pod_count = 0u;
    if (!build_pod_buffers(kernel, vk, pods, &pod_count, bindings, &binding_count)) {
        for (uint32_t i = 0u; i < pod_count; ++i) garnet_vk_buffer_destroy(vk, &pods[i]);
        pthread_mutex_unlock(&kernel->lock);
        return CL_OUT_OF_RESOURCES;
    }

    const cl_ulong sub_ns = garnet_cl_monotonic_ns();
    garnet_vk_dispatch_timestamps ts;
    const bool profile = (command_queue->properties & CL_QUEUE_PROFILING_ENABLE) != 0u;
    const garnet_vk_ndrange range = { { groups[0], groups[1], groups[2] }, { lws[0], lws[1], lws[2] },
                                    { offset[0], offset[1], offset[2] }, nd };
    const bool ok = garnet_vk_compute_dispatch(vk, kernel->pipeline, kernel->pipeline_layout, kernel->desc_layouts,
                                               kernel->set_count, bindings, binding_count, push_size > 0u ? push_buf : NULL, push_size,
                                               &range, profile, &ts);
    for (uint32_t i = 0u; i < pod_count; ++i) garnet_vk_buffer_destroy(vk, &pods[i]);
    pthread_mutex_unlock(&kernel->lock);

    if (!ok) return CL_OUT_OF_RESOURCES;

    if (event) {
        *event = garnet_cl_event_create_completed(command_queue, CL_COMMAND_NDRANGE_KERNEL, q_ns, sub_ns, &ts);
        if (!*event) return CL_OUT_OF_HOST_MEMORY;
    }
    return CL_SUCCESS;
}

cl_int clEnqueueTask(cl_command_queue command_queue, cl_kernel kernel, cl_uint num_events_in_wait_list,
                     const cl_event *event_wait_list, cl_event *event) {
    const size_t one = 1u;
    return clEnqueueNDRangeKernel(command_queue, kernel, 1u, NULL, &one, &one, num_events_in_wait_list, event_wait_list,
                                  event);
}
