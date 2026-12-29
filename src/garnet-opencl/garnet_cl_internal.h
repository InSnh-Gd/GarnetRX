#ifndef GARNET_CL_INTERNAL_H
#define GARNET_CL_INTERNAL_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "garnet_cl_spv_pure.h"
#include "garnet_cl_types.h"
#include "garnet_cl_vk.h"

#define GARNET_MAGIC_PLATFORM 0x4743504Cu
#define GARNET_MAGIC_DEVICE 0x47434456u
#define GARNET_MAGIC_CONTEXT 0x47434358u
#define GARNET_MAGIC_QUEUE 0x47435155u
#define GARNET_MAGIC_MEM 0x47434D4Du
#define GARNET_MAGIC_PROGRAM 0x47435052u
#define GARNET_MAGIC_KERNEL 0x47434B52u
#define GARNET_MAGIC_EVENT 0x47434556u
#define GARNET_MAGIC_SAMPLER 0x4743534Du

#define GARNET_CL_BUILD_LOG_CAP 4096u
#define GARNET_CL_MAX_EVENT_CBS 16u
#define GARNET_CL_MAX_DTOR_CBS 16u
#define GARNET_CL_MAX_ACTIVE_MAPS 32u
#define GARNET_CL_MAX_PUSH_BYTES 256u
#define GARNET_CL_MAX_DISPATCH_PARTS 65536u /* vkCmdDispatch calls recorded for one NDRange */

extern const cl_icd_dispatch garnet_cl_icd_dispatch_table;

typedef struct garnet_cl_ctx_dtor_cb {
    void (*fn)(cl_context ctx, void *user_data);
    void *user_data;
} garnet_cl_ctx_dtor_cb;

typedef struct garnet_cl_mem_dtor_cb {
    void (*fn)(cl_mem mem, void *user_data);
    void *user_data;
} garnet_cl_mem_dtor_cb;

struct _cl_platform_id {
    const cl_icd_dispatch *dispatch;
    uint32_t magic;
};

struct _cl_device_id {
    const cl_icd_dispatch *dispatch;
    uint32_t magic;
    cl_platform_id platform;
    garnet_vk_device *vk;
    uint32_t index;
};

struct _cl_context {
    const cl_icd_dispatch *dispatch;
    uint32_t magic;
    _Atomic uint32_t refcount;
    pthread_mutex_t lock;
    cl_platform_id platform;
    cl_uint num_devices;
    cl_device_id devices[GARNET_CL_MAX_DEVICES];
    cl_context_properties *properties;
    size_t property_count;
    void (*pfn_notify)(const char *, const void *, size_t, void *);
    void *user_data;
    garnet_cl_ctx_dtor_cb dtor_cbs[GARNET_CL_MAX_DTOR_CBS];
    uint32_t dtor_cb_count;
};

struct _cl_command_queue {
    const cl_icd_dispatch *dispatch;
    uint32_t magic;
    _Atomic uint32_t refcount;
    pthread_mutex_t lock;
    cl_context context;
    cl_device_id device;
    cl_command_queue_properties properties;
    cl_queue_properties *properties_array;
    size_t properties_array_count;
};

typedef struct garnet_cl_mem_mapping {
    bool active;
    void *host_ptr;
    bool owns_alloc;
    size_t offset;
    size_t size;
    cl_map_flags flags;
    size_t origin[3]; /* images: the mapped box and the pitches of host_ptr */
    size_t region[3];
    size_t row_pitch;
    size_t slice_pitch;
} garnet_cl_mem_mapping;

struct _cl_mem {
    const cl_icd_dispatch *dispatch;
    uint32_t magic;
    _Atomic uint32_t refcount;
    pthread_mutex_t lock;
    cl_context context;
    cl_mem_object_type type;
    cl_mem_flags flags;
    cl_mem_properties *properties;
    size_t property_count;
    size_t size;
    size_t offset;
    void *host_ptr;
    cl_mem parent;
    bool is_image;

    garnet_vk_buffer vk_buf;
    garnet_vk_image vk_img;
    cl_image_format img_format;
    cl_image_desc img_desc;
    size_t img_elem_size;
    size_t img_row_pitch;
    size_t img_slice_pitch;

    uint32_t map_count;
    garnet_cl_mem_mapping mappings[GARNET_CL_MAX_ACTIVE_MAPS];

    garnet_cl_mem_dtor_cb dtor_cbs[GARNET_CL_MAX_DTOR_CBS];
    uint32_t dtor_cb_count;
};

struct _cl_sampler {
    const cl_icd_dispatch *dispatch;
    uint32_t magic;
    _Atomic uint32_t refcount;
    cl_context context;
    cl_bool normalized_coords;
    cl_addressing_mode addressing_mode;
    cl_filter_mode filter_mode;
    cl_sampler_properties *properties;
    size_t property_count;
    VkSampler vk_sampler;
    VkSampler vk_sampler_normalized; /* the same with normalized coordinates; vk_sampler if it has them */
    uint32_t spv_mask; /* GARNET_SPV_SAMPLER_* */
};

typedef struct garnet_cl_spec_override {
    bool set;
    uint32_t spec_id;
    uint32_t size_bytes;
    uint8_t value[8];
} garnet_cl_spec_override;

/* One entry per specialised constant: the application overrides, plus what the dispatch
 * supplies (work-group size). Entry i keeps its value at data + 8 * i. */
#define GARNET_CL_MAX_SPEC_ENTRIES (2u * GARNET_SPV_MAX_SPEC_CONSTANTS + 8u)

typedef struct garnet_cl_spec_set {
    uint32_t count;
    VkSpecializationMapEntry entries[GARNET_CL_MAX_SPEC_ENTRIES];
    uint8_t data[GARNET_CL_MAX_SPEC_ENTRIES * 8u];
} garnet_cl_spec_set;

struct _cl_program {
    const cl_icd_dispatch *dispatch;
    uint32_t magic;
    _Atomic uint32_t refcount;
    pthread_mutex_t lock;
    cl_context context;
    char *source;
    size_t source_len;
    uint8_t *il_bytes;
    size_t il_len;
    bool has_il;
    bool has_source;

    garnet_spv_module spv;
    bool spv_valid;
    uint32_t live_kernels; /* under lock; the module cannot be rebuilt while there are any */

    cl_build_status build_status;
    cl_program_binary_type binary_type;
    char *build_options;
    char build_log[GARNET_CL_BUILD_LOG_CAP];

    VkShaderModule shader_module;
    /* created with shader_module from spv.literal_samplers, destroyed with it */
    VkSampler literal_samplers[GARNET_SPV_MAX_LITERAL_SAMPLERS];
    garnet_cl_spec_override spec_overrides[GARNET_SPV_MAX_SPEC_CONSTANTS];
    uint32_t spec_override_count;
};

typedef struct garnet_cl_bound_arg {
    bool is_set;
    cl_mem mem;
    cl_sampler sampler;
    uint8_t scalar[GARNET_SPV_MAX_POD_BYTES];
    size_t scalar_size;
    size_t local_size;
} garnet_cl_bound_arg;

struct _cl_kernel {
    const cl_icd_dispatch *dispatch;
    uint32_t magic;
    _Atomic uint32_t refcount;
    pthread_mutex_t lock;
    cl_program program;
    uint32_t kernel_index;
    garnet_spv_kernel info;
    garnet_cl_bound_arg args[GARNET_SPV_MAX_ARGS];

    VkDescriptorSetLayout desc_layouts[GARNET_SPV_MAX_SETS];
    uint32_t set_count;
    VkPipelineLayout pipeline_layout;
    VkPipeline pipeline;
    garnet_cl_spec_set pipeline_spec; /* what `pipeline` was specialised with */
};

typedef struct garnet_cl_event_cb {
    cl_int status;
    void (*fn)(cl_event, cl_int, void *);
    void *user_data;
    bool fired;
} garnet_cl_event_cb;

struct _cl_event {
    const cl_icd_dispatch *dispatch;
    uint32_t magic;
    _Atomic uint32_t refcount;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    cl_context context;
    cl_command_queue queue;
    cl_command_type command_type;
    cl_int status;
    bool profiling_enabled;
    cl_ulong ts_queued;
    cl_ulong ts_submit;
    cl_ulong ts_start;
    cl_ulong ts_end;
    garnet_cl_event_cb cbs[GARNET_CL_MAX_EVENT_CBS];
    uint32_t cb_count;
};

/* Global runtime state */
bool garnet_cl_ensure_init(void);
cl_platform_id garnet_cl_get_platform(void);
cl_uint garnet_cl_get_device_count(void);
cl_device_id garnet_cl_get_device(cl_uint index);

/* Handle validators (fail closed) */
bool garnet_cl_valid_platform(cl_platform_id p);
bool garnet_cl_valid_device(cl_device_id d);
bool garnet_cl_valid_context(cl_context c);
bool garnet_cl_valid_queue(cl_command_queue q);
bool garnet_cl_valid_mem(cl_mem m);
bool garnet_cl_valid_program(cl_program p);
bool garnet_cl_valid_kernel(cl_kernel k);
bool garnet_cl_valid_event(cl_event e);
bool garnet_cl_valid_sampler(cl_sampler s);

/* Shared helpers */
cl_int garnet_cl_copy_info(const void *src, size_t src_size, size_t dst_size, void *dst, size_t *dst_size_ret);
cl_int garnet_cl_wait_event_list(cl_context ctx, cl_uint num_events, const cl_event *event_list);
cl_event garnet_cl_event_create_completed(cl_command_queue queue, cl_command_type cmd_type, cl_ulong queued_ns,
                                          cl_ulong submit_ns, const garnet_vk_dispatch_timestamps *ts);
bool garnet_cl_context_has_device(cl_context ctx, cl_device_id dev);
garnet_vk_device *garnet_cl_context_primary_vk(cl_context ctx);

/* Stand-ins for the dispatch slots of features the library does not have (garnet_cl_optional.c) */
cl_int garnet_cl_unsupported(void);
void *garnet_cl_unsupported_create3(uintptr_t a, uintptr_t b, cl_int *errcode_ret);
void *garnet_cl_unsupported_create4(uintptr_t a, uintptr_t b, uintptr_t c, cl_int *errcode_ret);
void *garnet_cl_unsupported_create5(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, cl_int *errcode_ret);
void *garnet_cl_unsupported_create6(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, cl_int *errcode_ret);

#endif /* GARNET_CL_INTERNAL_H */
