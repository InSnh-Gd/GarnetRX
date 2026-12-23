/* Deprecated calls, and calls of features this device does not have. The ICD loader calls through the
 * dispatch table without checking it, so every slot needs a function. */
#include "garnet_cl_internal.h"

/* Deprecated */

cl_mem clCreateImage2D(cl_context context, cl_mem_flags flags, const cl_image_format *image_format, size_t image_width,
                       size_t image_height, size_t image_row_pitch, void *host_ptr, cl_int *errcode_ret) {
    cl_image_desc desc;
    memset(&desc, 0, sizeof(desc));
    desc.image_type = CL_MEM_OBJECT_IMAGE2D;
    desc.image_width = image_width;
    desc.image_height = image_height;
    desc.image_row_pitch = image_row_pitch;
    return clCreateImage(context, flags, image_format, &desc, host_ptr, errcode_ret);
}

cl_mem clCreateImage3D(cl_context context, cl_mem_flags flags, const cl_image_format *image_format, size_t image_width,
                       size_t image_height, size_t image_depth, size_t image_row_pitch, size_t image_slice_pitch,
                       void *host_ptr, cl_int *errcode_ret) {
    cl_image_desc desc;
    memset(&desc, 0, sizeof(desc));
    desc.image_type = CL_MEM_OBJECT_IMAGE3D;
    desc.image_width = image_width;
    desc.image_height = image_height;
    desc.image_depth = image_depth;
    desc.image_row_pitch = image_row_pitch;
    desc.image_slice_pitch = image_slice_pitch;
    return clCreateImage(context, flags, image_format, &desc, host_ptr, errcode_ret);
}

cl_int clEnqueueMarker(cl_command_queue command_queue, cl_event *event) {
    if (!garnet_cl_valid_queue(command_queue)) return CL_INVALID_COMMAND_QUEUE;
    if (!event) return CL_INVALID_VALUE;
    return clEnqueueMarkerWithWaitList(command_queue, 0u, NULL, event);
}

cl_int clEnqueueBarrier(cl_command_queue command_queue) {
    return clEnqueueBarrierWithWaitList(command_queue, 0u, NULL, NULL);
}

cl_int clEnqueueWaitForEvents(cl_command_queue command_queue, cl_uint num_events, const cl_event *event_list) {
    if (!garnet_cl_valid_queue(command_queue)) return CL_INVALID_COMMAND_QUEUE;
    if (num_events == 0u || !event_list) return CL_INVALID_VALUE;
    return clEnqueueBarrierWithWaitList(command_queue, num_events, event_list, NULL);
}

/* An error since OpenCL 1.1: a queue keeps the properties it was created with. */
cl_int clSetCommandQueueProperty(cl_command_queue command_queue, cl_command_queue_properties properties, cl_bool enable,
                                 cl_command_queue_properties *old_properties) {
    (void)properties;
    (void)enable;
    (void)old_properties;
    return garnet_cl_valid_queue(command_queue) ? CL_INVALID_OPERATION : CL_INVALID_COMMAND_QUEUE;
}

/* Unsupported, with a result the caller may rely on */

cl_int clCreateSubDevices(cl_device_id in_device, const cl_device_partition_property *properties, cl_uint num_devices,
                          cl_device_id *out_devices, cl_uint *num_devices_ret) {
    (void)properties;
    (void)num_devices;
    (void)out_devices;
    (void)num_devices_ret;
    return garnet_cl_valid_device(in_device) ? CL_INVALID_VALUE : CL_INVALID_DEVICE;
}

cl_program clCreateProgramWithBuiltInKernels(cl_context context, cl_uint num_devices, const cl_device_id *device_list,
                                             const char *kernel_names, cl_int *errcode_ret) {
    (void)num_devices;
    (void)device_list;
    (void)kernel_names;
    if (errcode_ret) *errcode_ret = garnet_cl_valid_context(context) ? CL_INVALID_VALUE : CL_INVALID_CONTEXT;
    return NULL;
}

void *clSVMAlloc(cl_context context, cl_bitfield flags, size_t size, cl_uint alignment) {
    (void)context;
    (void)flags;
    (void)size;
    (void)alignment;
    return NULL;
}

void clSVMFree(cl_context context, void *svm_pointer) {
    (void)context;
    (void)svm_pointer;
}

cl_mem clCreatePipe(cl_context context, cl_mem_flags flags, cl_uint pipe_packet_size, cl_uint pipe_max_packets,
                    const cl_pipe_properties *properties, cl_int *errcode_ret) {
    (void)flags;
    (void)pipe_packet_size;
    (void)pipe_max_packets;
    (void)properties;
    if (errcode_ret) *errcode_ret = garnet_cl_valid_context(context) ? CL_INVALID_OPERATION : CL_INVALID_CONTEXT;
    return NULL;
}

cl_int clSetKernelArgSVMPointer(cl_kernel kernel, cl_uint arg_index, const void *arg_value) {
    (void)arg_index;
    (void)arg_value;
    return garnet_cl_valid_kernel(kernel) ? CL_INVALID_OPERATION : CL_INVALID_KERNEL;
}

/* The rest only needs to fail. Callers pass more arguments than garnet_cl_unsupported() takes, which
 * the x86-64 and arm64 calling conventions allow: the caller owns the argument area. */
cl_int garnet_cl_unsupported(void) {
    return CL_INVALID_OPERATION;
}

/* Object creators report through their last argument, number 3 to 6, all passed in registers. */
#define CREATOR(name, ...)                                    \
    void *name(__VA_ARGS__, cl_int *errcode_ret) {            \
        if (errcode_ret) *errcode_ret = CL_INVALID_OPERATION; \
        return NULL;                                          \
    }
#define UNUSED_ARG __attribute__((unused)) uintptr_t
CREATOR(garnet_cl_unsupported_create3, UNUSED_ARG a, UNUSED_ARG b)
CREATOR(garnet_cl_unsupported_create4, UNUSED_ARG a, UNUSED_ARG b, UNUSED_ARG c)
CREATOR(garnet_cl_unsupported_create5, UNUSED_ARG a, UNUSED_ARG b, UNUSED_ARG c, UNUSED_ARG d)
CREATOR(garnet_cl_unsupported_create6, UNUSED_ARG a, UNUSED_ARG b, UNUSED_ARG c, UNUSED_ARG d, UNUSED_ARG e)
