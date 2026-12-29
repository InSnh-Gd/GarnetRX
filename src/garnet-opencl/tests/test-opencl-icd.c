#define _POSIX_C_SOURCE 200809L
#include "garnet_cl_spv_pure.h"
#include "garnet_cl_types.h"
#include "mock_vulkan_log.h"

#include <dlfcn.h>

#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int g_cb_count = 0;
static cl_int g_cb_last_status = 999;

static void on_event_cb(cl_event ev, cl_int status, void *user_data) {
    (void)ev;
    int *tag = (int *)user_data;
    if (tag) *tag = 42;
    g_cb_count++;
    g_cb_last_status = status;
}

static void on_mem_dtor(cl_mem m, void *user_data) {
    (void)m;
    int *tag = (int *)user_data;
    if (tag) (*tag)++;
}

static void on_ctx_dtor(cl_context c, void *user_data) {
    (void)c;
    int *tag = (int *)user_data;
    if (tag) (*tag)++;
}

static uint8_t *read_file_all(const char *path, size_t *len_out) {
    FILE *fp = fopen(path, "rb");
    assert(fp != NULL);
    assert(fseek(fp, 0, SEEK_END) == 0);
    const long sz = ftell(fp);
    assert(sz > 0);
    assert(fseek(fp, 0, SEEK_SET) == 0);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    assert(buf != NULL);
    assert(fread(buf, 1u, (size_t)sz, fp) == (size_t)sz);
    fclose(fp);
    *len_out = (size_t)sz;
    return buf;
}

/* 1. Platform/device enumeration, ICD dispatch table, dynamic properties */
static void test_platform_and_device(cl_platform_id *plat_out, cl_device_id *dev_out) {
    cl_uint nplat = 0u;
    assert(clIcdGetPlatformIDsKHR(0u, NULL, NULL) == CL_INVALID_VALUE);
    assert(clIcdGetPlatformIDsKHR(0u, NULL, &nplat) == CL_SUCCESS);
    assert(nplat == 1u);

    cl_platform_id plat = NULL;
    assert(clIcdGetPlatformIDsKHR(1u, &plat, NULL) == CL_SUCCESS);
    assert(plat != NULL);

    /* Verify Khronos ICD dispatch table at offset 0 of every dispatchable handle */
    const cl_icd_dispatch *const *disp_slot = (const cl_icd_dispatch *const *)plat;
    assert(*disp_slot != NULL);
    assert((*disp_slot)->clGetPlatformInfo == (void *)&clGetPlatformInfo);
    assert((*disp_slot)->clCreateProgramWithIL == (void *)&clCreateProgramWithIL);
    assert((*disp_slot)->clCreateBufferWithProperties == (void *)&clCreateBufferWithProperties);
    assert((*disp_slot)->clGetExtensionFunctionAddressForPlatform == (void *)&clGetExtensionFunctionAddressForPlatform);

    assert(clGetExtensionFunctionAddressForPlatform(plat, "clIcdGetPlatformIDsKHR") == (void *)&clIcdGetPlatformIDsKHR);
    assert(clGetExtensionFunctionAddressForPlatform(plat, "clCreateProgramWithILKHR") == (void *)&clCreateProgramWithIL);
    assert(clGetExtensionFunctionAddressForPlatform(plat, "clNoSuchExt") == NULL);

    char buf[512];
    size_t ret_sz = 0u;
    assert(clGetPlatformInfo(plat, CL_PLATFORM_VERSION, sizeof(buf), buf, &ret_sz) == CL_SUCCESS);
    assert(strstr(buf, "OpenCL 3.0") != NULL);
    assert(clGetPlatformInfo(plat, CL_PLATFORM_EXTENSIONS, sizeof(buf), buf, NULL) == CL_SUCCESS);
    assert(strstr(buf, "cl_khr_icd") != NULL);
    assert(strstr(buf, "cl_khr_il_program") != NULL);
    assert(clGetPlatformInfo(plat, CL_PLATFORM_ICD_SUFFIX_KHR, sizeof(buf), buf, NULL) == CL_SUCCESS);
    assert(strcmp(buf, "GARNET") == 0);
    assert(clGetPlatformInfo(plat, 0xFFFFu, sizeof(buf), buf, NULL) == CL_INVALID_VALUE);

    cl_uint ndev = 0u;
    assert(clGetDeviceIDs(plat, CL_DEVICE_TYPE_CPU, 0u, NULL, &ndev) == CL_DEVICE_NOT_FOUND);
    assert(clGetDeviceIDs(plat, 0u, 0u, NULL, &ndev) == CL_INVALID_DEVICE_TYPE);
    assert(clGetDeviceIDs(plat, CL_DEVICE_TYPE_GPU, 0u, NULL, &ndev) == CL_SUCCESS);
    assert(ndev == 1u);

    cl_device_id dev = NULL;
    assert(clGetDeviceIDs(plat, CL_DEVICE_TYPE_GPU, 1u, &dev, NULL) == CL_SUCCESS);
    assert(dev != NULL);

    /* Dynamic device name & CU count propagated from mock Vulkan ICD (never hardcoded) */
    const char *expected_name = getenv("GARNET_MOCK_VK_NAME");
    assert(clGetDeviceInfo(dev, CL_DEVICE_NAME, sizeof(buf), buf, NULL) == CL_SUCCESS);
    if (expected_name && expected_name[0]) {
        assert(strcmp(buf, expected_name) == 0);
    }

    cl_uint cus = 0u;
    assert(clGetDeviceInfo(dev, CL_DEVICE_MAX_COMPUTE_UNITS, sizeof(cus), &cus, NULL) == CL_SUCCESS);
    const char *expected_cus = getenv("GARNET_MOCK_VK_CUS");
    if (expected_cus && expected_cus[0]) {
        assert(cus == (cl_uint)atoi(expected_cus));
    }

    cl_uint max_clk = 0u;
    assert(clGetDeviceInfo(dev, CL_DEVICE_MAX_CLOCK_FREQUENCY, sizeof(max_clk), &max_clk, NULL) == CL_SUCCESS);
    const char *ts_period_env = getenv("GARNET_MOCK_VK_TIMESTAMP_PERIOD_NS");
    if (ts_period_env && ts_period_env[0]) {
        const double p = strtod(ts_period_env, NULL);
        if (p > 0.0 && p < 2.0) {
            const cl_uint expected_mhz = (cl_uint)(1000.0 / p + 0.5);
            assert(max_clk == expected_mhz);
        }
    } else {
        assert(max_clk > 0u);
    }

    cl_version dver = 0u;
    assert(clGetDeviceInfo(dev, CL_DEVICE_NUMERIC_VERSION, sizeof(dver), &dver, NULL) == CL_SUCCESS);
    assert(dver == CL_MAKE_VERSION(3, 0, 0));

    assert(clGetDeviceInfo(dev, CL_DEVICE_EXTENSIONS, sizeof(buf), buf, NULL) == CL_SUCCESS);
    assert(strstr(buf, "cl_khr_icd") != NULL);
    assert(strstr(buf, "cl_khr_il_program") != NULL);
    assert(strstr(buf, "cl_khr_fp16") != NULL);
    assert(strstr(buf, "cl_khr_int64_base_atomics") != NULL);
    assert(strstr(buf, "cl_khr_subgroups") != NULL);

    assert(clGetDeviceInfo(dev, CL_DEVICE_IL_VERSION, sizeof(buf), buf, NULL) == CL_SUCCESS);
    assert(strstr(buf, "SPIR-V") != NULL);

    /* OpenCL 3.0 CL_DEVICE_BUILT_IN_KERNELS_WITH_VERSION (0x1062) and CL_DEVICE_OPENCL_C_FEATURES */
    size_t bik_sz = 999u;
    assert(clGetDeviceInfo(dev, 0x1062, 0u, NULL, &bik_sz) == CL_SUCCESS);
    assert(bik_sz == 0u);

    cl_name_version feats[16];
    size_t feats_sz = 0u;
    assert(clGetDeviceInfo(dev, CL_DEVICE_OPENCL_C_FEATURES, sizeof(feats), feats, &feats_sz) == CL_SUCCESS);
    assert(feats_sz >= 5u * sizeof(cl_name_version));
    bool found_fp16 = false, found_subgroups = false, found_int64 = false;
    for (size_t i = 0u; i < feats_sz / sizeof(cl_name_version); ++i) {
        if (strcmp(feats[i].name, "__opencl_c_fp16") == 0) found_fp16 = true;
        if (strcmp(feats[i].name, "__opencl_c_subgroups") == 0) found_subgroups = true;
        if (strcmp(feats[i].name, "__opencl_c_int64") == 0) found_int64 = true;
    }
    assert(found_int64 && found_fp16 && found_subgroups);

    cl_ulong gmem = 0u, lmem = 0u;
    assert(clGetDeviceInfo(dev, CL_DEVICE_GLOBAL_MEM_SIZE, sizeof(gmem), &gmem, NULL) == CL_SUCCESS);
    assert(clGetDeviceInfo(dev, CL_DEVICE_LOCAL_MEM_SIZE, sizeof(lmem), &lmem, NULL) == CL_SUCCESS);
    assert(gmem >= 1024ull * 1024ull * 1024ull);
    assert(lmem >= 32768ull);
    assert(clGetDeviceInfo(NULL, CL_DEVICE_NAME, sizeof(buf), buf, NULL) == CL_INVALID_DEVICE);

    *plat_out = plat;
    *dev_out = dev;
    printf("[PASS] test_platform_and_device (%s, %u CUs)\n", expected_name ? expected_name : "default", cus);
}

/* 2. Context, command queue, event lifecycle & error handling */
static void test_context_queue_events(cl_platform_id plat, cl_device_id dev) {
    cl_int err = 0;
    assert(clCreateContext(NULL, 0u, &dev, NULL, NULL, &err) == NULL && err == CL_INVALID_VALUE);
    assert(clCreateContext(NULL, 1u, NULL, NULL, NULL, &err) == NULL && err == CL_INVALID_VALUE);

    const cl_context_properties bad_props[] = { 0xDEAD, 1, 0 };
    assert(clCreateContext(bad_props, 1u, &dev, NULL, NULL, &err) == NULL && err == CL_INVALID_PROPERTY);

    const cl_context_properties props[] = { CL_CONTEXT_PLATFORM, (cl_context_properties)(intptr_t)plat, 0 };
    cl_context ctx = clCreateContext(props, 1u, &dev, NULL, NULL, &err);
    assert(ctx != NULL && err == CL_SUCCESS);

    int ctx_dtor_hit = 0;
    assert(clSetContextDestructorCallback(ctx, on_ctx_dtor, &ctx_dtor_hit) == CL_SUCCESS);

    cl_uint rc = 0u;
    assert(clRetainContext(ctx) == CL_SUCCESS);
    assert(clGetContextInfo(ctx, CL_CONTEXT_REFERENCE_COUNT, sizeof(rc), &rc, NULL) == CL_SUCCESS && rc == 2u);
    assert(clReleaseContext(ctx) == CL_SUCCESS);
    assert(clGetContextInfo(ctx, CL_CONTEXT_REFERENCE_COUNT, sizeof(rc), &rc, NULL) == CL_SUCCESS && rc == 1u);

    /* Queue creation: in-order, out-of-order + profiling, invalid props */
    const cl_queue_properties bad_qprops[] = { CL_QUEUE_PROPERTIES, 0xFFFFu, 0u };
    assert(clCreateCommandQueueWithProperties(ctx, dev, bad_qprops, &err) == NULL && err == CL_INVALID_QUEUE_PROPERTIES);

    const cl_queue_properties qprops[] = {
        CL_QUEUE_PROPERTIES, CL_QUEUE_OUT_OF_ORDER_EXEC_MODE_ENABLE | CL_QUEUE_PROFILING_ENABLE, 0u
    };
    cl_command_queue q = clCreateCommandQueueWithProperties(ctx, dev, qprops, &err);
    assert(q != NULL && err == CL_SUCCESS);
    assert(clRetainCommandQueue(q) == CL_SUCCESS);
    assert(clGetCommandQueueInfo(q, CL_QUEUE_REFERENCE_COUNT, sizeof(rc), &rc, NULL) == CL_SUCCESS && rc == 2u);
    assert(clReleaseCommandQueue(q) == CL_SUCCESS);

    /* User events & callbacks */
    cl_event uev = clCreateUserEvent(ctx, &err);
    assert(uev != NULL && err == CL_SUCCESS);
    int cb_tag = 0;
    g_cb_count = 0;
    assert(clSetEventCallback(uev, CL_COMPLETE, on_event_cb, &cb_tag) == CL_SUCCESS);
    assert(g_cb_count == 0);
    assert(clSetUserEventStatus(uev, CL_COMPLETE) == CL_SUCCESS);
    assert(g_cb_count == 1 && cb_tag == 42 && g_cb_last_status == CL_COMPLETE);
    assert(clSetUserEventStatus(uev, CL_COMPLETE) == CL_INVALID_OPERATION);
    assert(clWaitForEvents(1u, &uev) == CL_SUCCESS);

    /* Callback on already-completed event fires immediately */
    assert(clSetEventCallback(uev, CL_COMPLETE, on_event_cb, &cb_tag) == CL_SUCCESS);
    assert(g_cb_count == 2);

    /* Marker & barrier with wait list */
    cl_event mev = NULL;
    assert(clEnqueueMarkerWithWaitList(q, 1u, &uev, &mev) == CL_SUCCESS && mev != NULL);
    assert(clEnqueueBarrierWithWaitList(q, 1u, &mev, NULL) == CL_SUCCESS);
    assert(clFlush(q) == CL_SUCCESS);
    assert(clFinish(q) == CL_SUCCESS);

    /* Failed user event propagates CL_EXEC_STATUS_ERROR_FOR_EVENTS_IN_WAIT_LIST */
    cl_event fail_ev = clCreateUserEvent(ctx, &err);
    assert(fail_ev != NULL && err == CL_SUCCESS);
    assert(clSetUserEventStatus(fail_ev, -1) == CL_SUCCESS);
    assert(clWaitForEvents(1u, &fail_ev) == CL_EXEC_STATUS_ERROR_FOR_EVENTS_IN_WAIT_LIST);
    assert(clEnqueueMarkerWithWaitList(q, 1u, &fail_ev, NULL) == CL_EXEC_STATUS_ERROR_FOR_EVENTS_IN_WAIT_LIST);

    assert(clReleaseEvent(fail_ev) == CL_SUCCESS);
    assert(clReleaseEvent(mev) == CL_SUCCESS);
    assert(clReleaseEvent(uev) == CL_SUCCESS);
    assert(clReleaseCommandQueue(q) == CL_SUCCESS);
    assert(clReleaseContext(ctx) == CL_SUCCESS);
    assert(ctx_dtor_hit == 1);
    printf("[PASS] test_context_queue_events\n");
}

/* 3. Buffers, sub-buffers, images, map/unmap, fill/copy, bounds/overflow checks */
static void test_memory_objects(cl_platform_id plat, cl_device_id dev) {
    cl_int err = 0;
    const cl_context_properties props[] = { CL_CONTEXT_PLATFORM, (cl_context_properties)(intptr_t)plat, 0 };
    cl_context ctx = clCreateContext(props, 1u, &dev, NULL, NULL, &err);
    assert(ctx != NULL);
    cl_command_queue q = clCreateCommandQueue(ctx, dev, CL_QUEUE_PROFILING_ENABLE, &err);
    assert(q != NULL);

    /* Negative buffer creation checks */
    assert(clCreateBuffer(ctx, CL_MEM_READ_WRITE, 0u, NULL, &err) == NULL && err == CL_INVALID_BUFFER_SIZE);
    assert(clCreateBuffer(ctx, CL_MEM_READ_ONLY | CL_MEM_WRITE_ONLY, 64u, NULL, &err) == NULL &&
           err == CL_INVALID_VALUE);
    assert(clCreateBuffer(ctx, CL_MEM_COPY_HOST_PTR, 64u, NULL, &err) == NULL && err == CL_INVALID_HOST_PTR);
    uint8_t host_init[512];
    for (size_t i = 0u; i < sizeof(host_init); ++i) host_init[i] = (uint8_t)(i & 0xFFu);
    assert(clCreateBuffer(ctx, CL_MEM_READ_WRITE, 64u, host_init, &err) == NULL && err == CL_INVALID_HOST_PTR);

    /* COPY_HOST_PTR + read/write/copy/fill roundtrip */
    cl_mem buf_a = clCreateBuffer(ctx, CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR, sizeof(host_init), host_init, &err);
    assert(buf_a != NULL && err == CL_SUCCESS);
    int dtor_tag = 0;
    assert(clSetMemObjectDestructorCallback(buf_a, on_mem_dtor, &dtor_tag) == CL_SUCCESS);

    uint8_t readback[512];
    memset(readback, 0, sizeof(readback));
    assert(clEnqueueReadBuffer(q, buf_a, CL_TRUE, 0u, sizeof(readback), readback, 0u, NULL, NULL) == CL_SUCCESS);
    assert(memcmp(host_init, readback, sizeof(host_init)) == 0);

    /* Bounds & overflow rejections */
    assert(clEnqueueReadBuffer(q, buf_a, CL_TRUE, sizeof(host_init), 1u, readback, 0u, NULL, NULL) == CL_INVALID_VALUE);
    assert(clEnqueueReadBuffer(q, buf_a, CL_TRUE, SIZE_MAX - 8u, 16u, readback, 0u, NULL, NULL) == CL_INVALID_VALUE);

    /* Copy + overlap rejection */
    cl_mem buf_b = clCreateBuffer(ctx, CL_MEM_READ_WRITE | CL_MEM_ALLOC_HOST_PTR, sizeof(host_init), NULL, &err);
    assert(buf_b != NULL && err == CL_SUCCESS);
    assert(clEnqueueCopyBuffer(q, buf_a, buf_b, 0u, 0u, sizeof(host_init), 0u, NULL, NULL) == CL_SUCCESS);
    assert(clEnqueueCopyBuffer(q, buf_a, buf_a, 16u, 32u, 64u, 0u, NULL, NULL) == CL_MEM_COPY_OVERLAP);
    memset(readback, 0, sizeof(readback));
    assert(clEnqueueReadBuffer(q, buf_b, CL_TRUE, 0u, sizeof(readback), readback, 0u, NULL, NULL) == CL_SUCCESS);
    assert(memcmp(host_init, readback, sizeof(host_init)) == 0);

    /* Fill buffer (4-byte and 16-byte patterns) */
    const uint32_t pat4 = 0xDEADBEEFu;
    assert(clEnqueueFillBuffer(q, buf_b, &pat4, sizeof(pat4), 0u, 128u, 0u, NULL, NULL) == CL_SUCCESS);
    uint32_t words[32];
    assert(clEnqueueReadBuffer(q, buf_b, CL_TRUE, 0u, sizeof(words), words, 0u, NULL, NULL) == CL_SUCCESS);
    for (size_t i = 0u; i < 32u; ++i) assert(words[i] == pat4);

    /* Map & unmap with USE_HOST_PTR */
    uint8_t use_host[256];
    memset(use_host, 0x33, sizeof(use_host));
    cl_mem buf_u = clCreateBuffer(ctx, CL_MEM_READ_WRITE | CL_MEM_USE_HOST_PTR, sizeof(use_host), use_host, &err);
    assert(buf_u != NULL && err == CL_SUCCESS);
    void *mapped = clEnqueueMapBuffer(q, buf_u, CL_TRUE, CL_MAP_READ | CL_MAP_WRITE, 0u, sizeof(use_host), 0u, NULL,
                                      NULL, &err);
    assert(mapped == use_host && err == CL_SUCCESS);
    cl_uint map_cnt = 0u;
    assert(clGetMemObjectInfo(buf_u, CL_MEM_MAP_COUNT, sizeof(map_cnt), &map_cnt, NULL) == CL_SUCCESS && map_cnt == 1u);
    ((uint8_t *)mapped)[17] = 0x99u;
    assert(clEnqueueUnmapMemObject(q, buf_u, mapped, 0u, NULL, NULL) == CL_SUCCESS);
    assert(clEnqueueUnmapMemObject(q, buf_u, mapped, 0u, NULL, NULL) == CL_INVALID_VALUE);
    uint8_t check_u[256];
    assert(clEnqueueReadBuffer(q, buf_u, CL_TRUE, 0u, sizeof(check_u), check_u, 0u, NULL, NULL) == CL_SUCCESS);
    assert(check_u[17] == 0x99u);

    /* Sub-buffer creation, alignment, bounds/overflow & nested rejection */
    cl_buffer_region bad_align = { 4u, 64u };
    assert(clCreateSubBuffer(buf_a, CL_MEM_READ_WRITE, CL_BUFFER_CREATE_TYPE_REGION, &bad_align, &err) == NULL &&
           err == CL_MISALIGNED_SUB_BUFFER_OFFSET);
    cl_buffer_region bad_ovf = { SIZE_MAX - 127u, 256u };
    assert(clCreateSubBuffer(buf_a, CL_MEM_READ_WRITE, CL_BUFFER_CREATE_TYPE_REGION, &bad_ovf, &err) == NULL &&
           err == CL_INVALID_VALUE);

    cl_buffer_region sub_reg = { 256u, 256u };
    cl_mem sub = clCreateSubBuffer(buf_a, CL_MEM_READ_WRITE, CL_BUFFER_CREATE_TYPE_REGION, &sub_reg, &err);
    assert(sub != NULL && err == CL_SUCCESS);
    assert(clCreateSubBuffer(sub, CL_MEM_READ_WRITE, CL_BUFFER_CREATE_TYPE_REGION, &sub_reg, &err) == NULL &&
           err == CL_INVALID_MEM_OBJECT);
    uint8_t sub_out[256];
    assert(clEnqueueReadBuffer(q, sub, CL_TRUE, 0u, sizeof(sub_out), sub_out, 0u, NULL, NULL) == CL_SUCCESS);
    assert(memcmp(sub_out, host_init + 256u, 256u) == 0);

    /* 2D & 3D images */
    cl_uint nfmt = 0u;
    assert(clGetSupportedImageFormats(ctx, CL_MEM_READ_WRITE, CL_MEM_OBJECT_IMAGE2D, 0u, NULL, &nfmt) == CL_SUCCESS);
    assert(nfmt > 0u);

    const cl_image_format rgba8 = { CL_RGBA, CL_UNORM_INT8 };
    cl_image_desc desc2d;
    memset(&desc2d, 0, sizeof(desc2d));
    desc2d.image_type = CL_MEM_OBJECT_IMAGE2D;
    desc2d.image_width = 8u;
    desc2d.image_height = 4u;
    uint8_t img_src[8u * 4u * 4u];
    for (size_t i = 0u; i < sizeof(img_src); ++i) img_src[i] = (uint8_t)((i * 7u) & 0xFFu);
    cl_mem img1 = clCreateImage(ctx, CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR, &rgba8, &desc2d, img_src, &err);
    assert(img1 != NULL && err == CL_SUCCESS);
    cl_mem img2 = clCreateImage(ctx, CL_MEM_READ_WRITE, &rgba8, &desc2d, NULL, &err);
    assert(img2 != NULL && err == CL_SUCCESS);

    const size_t origin[3] = { 0u, 0u, 0u };
    const size_t region[3] = { 8u, 4u, 1u };
    assert(clEnqueueCopyImage(q, img1, img2, origin, origin, region, 0u, NULL, NULL) == CL_SUCCESS);
    uint8_t img_dst[sizeof(img_src)];
    memset(img_dst, 0, sizeof(img_dst));
    assert(clEnqueueReadImage(q, img2, CL_TRUE, origin, region, 0u, 0u, img_dst, 0u, NULL, NULL) == CL_SUCCESS);
    assert(memcmp(img_src, img_dst, sizeof(img_src)) == 0);

    /* 3D image creation */
    cl_image_desc desc3d;
    memset(&desc3d, 0, sizeof(desc3d));
    desc3d.image_type = CL_MEM_OBJECT_IMAGE3D;
    desc3d.image_width = 4u;
    desc3d.image_height = 4u;
    desc3d.image_depth = 2u;
    cl_mem img3d = clCreateImage(ctx, CL_MEM_READ_WRITE, &rgba8, &desc3d, NULL, &err);
    assert(img3d != NULL && err == CL_SUCCESS);
    size_t img_d = 0u;
    assert(clGetImageInfo(img3d, CL_IMAGE_DEPTH, sizeof(img_d), &img_d, NULL) == CL_SUCCESS && img_d == 2u);

    /* 1D image write/read roundtrip */
    cl_image_desc desc1d;
    memset(&desc1d, 0, sizeof(desc1d));
    desc1d.image_type = CL_MEM_OBJECT_IMAGE1D;
    desc1d.image_width = 16u;
    cl_mem img1d = clCreateImage(ctx, CL_MEM_READ_WRITE, &rgba8, &desc1d, NULL, &err);
    assert(img1d != NULL && err == CL_SUCCESS);
    uint8_t row1d_in[16u * 4u], row1d_out[16u * 4u];
    for (size_t i = 0u; i < sizeof(row1d_in); ++i) row1d_in[i] = (uint8_t)(0xA0u + (i & 0x3Fu));
    const size_t reg1d[3] = { 16u, 1u, 1u };
    assert(clEnqueueWriteImage(q, img1d, CL_TRUE, origin, reg1d, 0u, 0u, row1d_in, 0u, NULL, NULL) == CL_SUCCESS);
    assert(clEnqueueReadImage(q, img1d, CL_TRUE, origin, reg1d, 0u, 0u, row1d_out, 0u, NULL, NULL) == CL_SUCCESS);
    assert(memcmp(row1d_in, row1d_out, sizeof(row1d_in)) == 0);

    /* Buffer rect write/read roundtrip */
    uint8_t rect_in[64], rect_out[64];
    for (size_t i = 0u; i < sizeof(rect_in); ++i) rect_in[i] = (uint8_t)(i ^ 0x5Au);
    memset(rect_out, 0, sizeof(rect_out));
    const size_t r_orig[3] = { 0u, 0u, 0u };
    const size_t r_reg[3] = { 16u, 4u, 1u };
    assert(clEnqueueWriteBufferRect(q, buf_b, CL_TRUE, r_orig, r_orig, r_reg, 16u, 0u, 16u, 0u, rect_in, 0u, NULL,
                                    NULL) == CL_SUCCESS);
    assert(clEnqueueReadBufferRect(q, buf_b, CL_TRUE, r_orig, r_orig, r_reg, 16u, 0u, 16u, 0u, rect_out, 0u, NULL,
                                   NULL) == CL_SUCCESS);
    assert(memcmp(rect_in, rect_out, sizeof(rect_in)) == 0);

    /* Sampler */
    cl_sampler samp = clCreateSampler(ctx, CL_TRUE, CL_ADDRESS_CLAMP_TO_EDGE, CL_FILTER_LINEAR, &err);
    assert(samp != NULL && err == CL_SUCCESS);
    assert(clReleaseSampler(samp) == CL_SUCCESS);

    assert(clReleaseMemObject(img1d) == CL_SUCCESS);
    assert(clReleaseMemObject(img3d) == CL_SUCCESS);
    assert(clReleaseMemObject(img2) == CL_SUCCESS);
    assert(clReleaseMemObject(img1) == CL_SUCCESS);
    assert(clReleaseMemObject(sub) == CL_SUCCESS);
    assert(clReleaseMemObject(buf_u) == CL_SUCCESS);
    assert(clReleaseMemObject(buf_b) == CL_SUCCESS);
    assert(clReleaseMemObject(buf_a) == CL_SUCCESS);
    assert(dtor_tag == 1);
    assert(clReleaseCommandQueue(q) == CL_SUCCESS);
    assert(clReleaseContext(ctx) == CL_SUCCESS);
    printf("[PASS] test_memory_objects\n");
}

/* 4. Pure-C SPIR-V reflection & fuzz/corruption resilience */
static void test_spv_reflection_and_fuzz(const uint8_t *spv_bytes, size_t spv_len) {
    garnet_spv_module mod;
    assert(garnet_spv_parse(spv_bytes, spv_len, &mod) == GARNET_SPV_OK);
    assert(mod.kernel_count == 1u);
    const garnet_spv_kernel *k = &mod.kernels[0];
    assert(strcmp(k->name, "vec_add_scale") == 0);
    assert(k->has_local_size && k->local_size[0] == 64u && k->local_size[1] == 1u && k->local_size[2] == 1u);
    /* 3 storage buffers + 2 push-constant scalars + 1 workgroup local array = 6 args */
    assert(k->arg_count == 6u);
    assert(k->args[0].kind == GARNET_SPV_ARG_BUFFER && k->args[0].binding == 0u);
    assert(k->args[1].kind == GARNET_SPV_ARG_BUFFER && k->args[1].binding == 1u);
    assert(k->args[2].kind == GARNET_SPV_ARG_BUFFER && k->args[2].binding == 2u);
    assert(k->args[3].kind == GARNET_SPV_ARG_SCALAR && k->args[3].push_offset == 0u && k->args[3].size_bytes == 4u);
    assert(k->args[4].kind == GARNET_SPV_ARG_SCALAR && k->args[4].push_offset == 4u && k->args[4].size_bytes == 4u);
    assert(k->args[5].kind == GARNET_SPV_ARG_LOCAL_MEM && k->args[5].has_spec_id && k->args[5].spec_id == 0u);
    assert(k->push_constant_size == 8u);
    assert(mod.spec_const_count == 1u && mod.spec_consts[0].spec_id == 0u);

    /* Explicit malformed cases */
    assert(garnet_spv_parse(NULL, 20u, &mod) == GARNET_SPV_ERR_NULL_INPUT);
    assert(garnet_spv_parse(spv_bytes, 16u, &mod) == GARNET_SPV_ERR_TRUNCATED);
    assert(garnet_spv_parse(spv_bytes, 22u, &mod) == GARNET_SPV_ERR_BAD_ALIGNMENT);

    uint32_t bad_magic[6] = { 0x12345678u, 0x00010500u, 0u, 8u, 0u, 0x00010000u };
    assert(garnet_spv_parse(bad_magic, sizeof(bad_magic), &mod) == GARNET_SPV_ERR_BAD_MAGIC);

    uint32_t zero_wc[6] = { GARNET_SPV_MAGIC, 0x00010500u, 0u, 8u, 0u, 0x00000000u };
    assert(garnet_spv_parse(zero_wc, sizeof(zero_wc), &mod) == GARNET_SPV_ERR_BAD_WORD_COUNT);

    uint32_t ovf_wc[6] = { GARNET_SPV_MAGIC, 0x00010500u, 0u, 8u, 0u, 0xFFFF000Fu };
    assert(garnet_spv_parse(ovf_wc, sizeof(ovf_wc), &mod) == GARNET_SPV_ERR_BAD_WORD_COUNT);

    uint32_t no_ep[5] = { GARNET_SPV_MAGIC, 0x00010500u, 0u, 8u, 0u };
    assert(garnet_spv_parse(no_ep, sizeof(no_ep), &mod) == GARNET_SPV_ERR_NO_ENTRY_POINT);

    /* Deterministic PRNG fuzz loop: 512 mutated SPIR-V blobs must never crash under ASan+UBSan */
    uint8_t *mut = (uint8_t *)malloc(spv_len);
    assert(mut != NULL);
    uint32_t rng = 0xC0FFEE11u;
    for (int iter = 0; iter < 512; ++iter) {
        memcpy(mut, spv_bytes, spv_len);
        const int flips = 1 + (iter % 8);
        for (int f = 0; f < flips; ++f) {
            rng = rng * 1664525u + 1013904223u;
            const size_t idx = rng % spv_len;
            rng = rng * 1664525u + 1013904223u;
            mut[idx] ^= (uint8_t)(rng >> 24u);
        }
        const size_t cut_len = (iter % 7 == 0) ? (rng % spv_len) : spv_len;
        (void)garnet_spv_parse(mut, cut_len, &mod);
    }
    free(mut);
    printf("[PASS] test_spv_reflection_and_fuzz (512 fuzz mutations clean)\n");
}

/* 5. End-to-end SPIR-V program -> kernel -> dispatch -> profiling timestamps -> verified data */
static void test_end_to_end_dispatch(cl_platform_id plat, cl_device_id dev, const uint8_t *spv_bytes, size_t spv_len) {
    cl_int err = 0;
    const cl_context_properties props[] = { CL_CONTEXT_PLATFORM, (cl_context_properties)(intptr_t)plat, 0 };
    cl_context ctx = clCreateContext(props, 1u, &dev, NULL, NULL, &err);
    assert(ctx != NULL);
    cl_command_queue q = clCreateCommandQueue(ctx, dev, CL_QUEUE_PROFILING_ENABLE, &err);
    assert(q != NULL);

    /* Malformed SPIR-V fails closed in clCreateProgramWithIL */
    const uint32_t bad_il[6] = { 0xBAD0BEEFu, 0u, 0u, 1u, 0u, 0u };
    assert(clCreateProgramWithIL(ctx, bad_il, sizeof(bad_il), &err) == NULL && err == CL_INVALID_VALUE);

    cl_program prog = clCreateProgramWithIL(ctx, spv_bytes, spv_len, &err);
    assert(prog != NULL && err == CL_SUCCESS);

    const uint32_t tile_spec = 128u;
    assert(clSetProgramSpecializationConstant(prog, 99u, sizeof(tile_spec), &tile_spec) == CL_INVALID_SPEC_ID);
    assert(clSetProgramSpecializationConstant(prog, 0u, sizeof(tile_spec), &tile_spec) == CL_SUCCESS);

    assert(clBuildProgram(prog, 1u, &dev, "", NULL, NULL) == CL_SUCCESS);

    cl_build_status bstat = CL_BUILD_NONE;
    assert(clGetProgramBuildInfo(prog, dev, CL_PROGRAM_BUILD_STATUS, sizeof(bstat), &bstat, NULL) == CL_SUCCESS);
    assert(bstat == CL_BUILD_SUCCESS);

    assert(clCreateKernel(prog, "nonexistent", &err) == NULL && err == CL_INVALID_KERNEL_NAME);
    cl_kernel kern = clCreateKernel(prog, "vec_add_scale", &err);
    assert(kern != NULL && err == CL_SUCCESS);

    cl_uint nargs = 0u;
    assert(clGetKernelInfo(kern, CL_KERNEL_NUM_ARGS, sizeof(nargs), &nargs, NULL) == CL_SUCCESS && nargs == 6u);
    cl_kernel_arg_address_qualifier aq = 0u;
    assert(clGetKernelArgInfo(kern, 0u, CL_KERNEL_ARG_ADDRESS_QUALIFIER, sizeof(aq), &aq, NULL) == CL_SUCCESS &&
           aq == CL_KERNEL_ARG_ADDRESS_GLOBAL);
    assert(clGetKernelArgInfo(kern, 5u, CL_KERNEL_ARG_ADDRESS_QUALIFIER, sizeof(aq), &aq, NULL) == CL_SUCCESS &&
           aq == CL_KERNEL_ARG_ADDRESS_LOCAL);
    size_t cwg[3] = { 0u, 0u, 0u };
    assert(clGetKernelWorkGroupInfo(kern, dev, CL_KERNEL_COMPILE_WORK_GROUP_SIZE, sizeof(cwg), cwg, NULL) ==
           CL_SUCCESS);
    assert(cwg[0] == 64u && cwg[1] == 1u && cwg[2] == 1u);
    char knames[128];
    assert(clGetProgramInfo(prog, CL_PROGRAM_KERNEL_NAMES, sizeof(knames), knames, NULL) == CL_SUCCESS);
    assert(strcmp(knames, "vec_add_scale") == 0);

    const size_t n = 256u;
    float a[256], b[256], c[256];
    for (size_t i = 0u; i < n; ++i) {
        a[i] = (float)i * 1.5f;
        b[i] = (float)(n - i) * 0.25f;
        c[i] = -1.0f;
    }

    cl_mem ma = clCreateBuffer(ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, sizeof(a), a, &err);
    cl_mem mb = clCreateBuffer(ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, sizeof(b), b, &err);
    cl_mem mc = clCreateBuffer(ctx, CL_MEM_WRITE_ONLY, sizeof(c), NULL, &err);
    assert(ma && mb && mc);

    const uint32_t count_arg = (uint32_t)n;
    const float scale_arg = 2.5f;

    /* Dispatch before setting all args must fail closed */
    const size_t gws = n;
    const size_t lws = 64u;
    assert(clEnqueueNDRangeKernel(q, kern, 1u, NULL, &gws, &lws, 0u, NULL, NULL) == CL_INVALID_KERNEL_ARGS);

    /* Arg validation negative tests */
    assert(clSetKernelArg(kern, 3u, 2u, &count_arg) == CL_INVALID_ARG_SIZE);
    assert(clSetKernelArg(kern, 5u, 256u, &count_arg) == CL_INVALID_ARG_VALUE);
    assert(clSetKernelArg(kern, 5u, 0u, NULL) == CL_INVALID_ARG_SIZE);
    assert(clSetKernelArg(kern, 99u, sizeof(cl_mem), &ma) == CL_INVALID_ARG_INDEX);

    assert(clSetKernelArg(kern, 0u, sizeof(cl_mem), &ma) == CL_SUCCESS);
    assert(clSetKernelArg(kern, 1u, sizeof(cl_mem), &mb) == CL_SUCCESS);
    assert(clSetKernelArg(kern, 2u, sizeof(cl_mem), &mc) == CL_SUCCESS);
    assert(clSetKernelArg(kern, 3u, sizeof(count_arg), &count_arg) == CL_SUCCESS);
    assert(clSetKernelArg(kern, 4u, sizeof(scale_arg), &scale_arg) == CL_SUCCESS);
    assert(clSetKernelArg(kern, 5u, 256u, NULL) == CL_SUCCESS);

    /* Work-dim / work-group-size negative tests */
    assert(clEnqueueNDRangeKernel(q, kern, 0u, NULL, &gws, &lws, 0u, NULL, NULL) == CL_INVALID_WORK_DIMENSION);
    assert(clEnqueueNDRangeKernel(q, kern, 4u, NULL, &gws, &lws, 0u, NULL, NULL) == CL_INVALID_WORK_DIMENSION);
    const size_t bad_lws = 4096u;
    assert(clEnqueueNDRangeKernel(q, kern, 1u, NULL, &gws, &bad_lws, 0u, NULL, NULL) == CL_INVALID_WORK_ITEM_SIZE);

    /* Execute kernel with profiling event */
    cl_event ev = NULL;
    const size_t offset = 0u;
    assert(clEnqueueNDRangeKernel(q, kern, 1u, &offset, &gws, &lws, 0u, NULL, &ev) == CL_SUCCESS);
    assert(ev != NULL);
    assert(clFinish(q) == CL_SUCCESS);

    /* Verify Vulkan timestamp-backed profiling info */
    cl_ulong ts_q = 0u, ts_sub = 0u, ts_start = 0u, ts_end = 0u;
    assert(clGetEventProfilingInfo(ev, CL_PROFILING_COMMAND_QUEUED, sizeof(ts_q), &ts_q, NULL) == CL_SUCCESS);
    assert(clGetEventProfilingInfo(ev, CL_PROFILING_COMMAND_SUBMIT, sizeof(ts_sub), &ts_sub, NULL) == CL_SUCCESS);
    assert(clGetEventProfilingInfo(ev, CL_PROFILING_COMMAND_START, sizeof(ts_start), &ts_start, NULL) == CL_SUCCESS);
    assert(clGetEventProfilingInfo(ev, CL_PROFILING_COMMAND_END, sizeof(ts_end), &ts_end, NULL) == CL_SUCCESS);
    assert(ts_q <= ts_sub);
    assert(ts_sub <= ts_start && ts_end >= ts_start); /* all four come from one clock */

    /* Read back and verify computed vector results */
    assert(clEnqueueReadBuffer(q, mc, CL_TRUE, 0u, sizeof(c), c, 1u, &ev, NULL) == CL_SUCCESS);
    for (size_t i = 0u; i < n; ++i) {
        const float expected = (a[i] + b[i]) * scale_arg;
        assert(fabsf(c[i] - expected) < 1e-4f);
    }

    /* Also test cloned kernel with NULL local_work_size & 2D dispatch */
    cl_kernel clone = clCloneKernel(kern, &err);
    assert(clone != NULL && err == CL_SUCCESS);
    const size_t gws2[2] = { 64u, 16u };
    assert(clEnqueueNDRangeKernel(q, clone, 2u, NULL, gws2, NULL, 0u, NULL, NULL) == CL_SUCCESS);

    size_t sg_max = 0u;
    assert(clGetKernelSubGroupInfo(kern, dev, CL_KERNEL_MAX_SUB_GROUP_SIZE_FOR_NDRANGE, sizeof(lws), &lws,
                                   sizeof(sg_max), &sg_max, NULL) == CL_SUCCESS);
    assert(sg_max == 32u);

    assert(clReleaseKernel(clone) == CL_SUCCESS);
    assert(clReleaseEvent(ev) == CL_SUCCESS);
    assert(clReleaseMemObject(mc) == CL_SUCCESS);
    assert(clReleaseMemObject(mb) == CL_SUCCESS);
    assert(clReleaseMemObject(ma) == CL_SUCCESS);
    assert(clReleaseKernel(kern) == CL_SUCCESS);
    assert(clReleaseProgram(prog) == CL_SUCCESS);
    assert(clReleaseCommandQueue(q) == CL_SUCCESS);
    assert(clReleaseContext(ctx) == CL_SUCCESS);
    printf("[PASS] test_end_to_end_dispatch (gpu_delta_ns=%llu)\n", (unsigned long long)(ts_end - ts_start));
}

/* Secondary threads on macOS get a 512 KiB stack; program creation must fit in it. */
typedef struct small_stack_job {
    cl_context ctx;
    cl_device_id dev;
    const uint8_t *spv;
    size_t spv_len;
} small_stack_job; /* GARNET_OPENCL_CLSPV names the mock compiler while this runs */

static void *small_stack_create_programs(void *raw) {
    const small_stack_job *j = (const small_stack_job *)raw;
    cl_int err = 0;
    cl_program il = clCreateProgramWithIL(j->ctx, j->spv, j->spv_len, &err);
    assert(il != NULL && err == CL_SUCCESS);
    assert(clBuildProgram(il, 1u, &j->dev, "", NULL, NULL) == CL_SUCCESS);
    cl_program bin = clCreateProgramWithBinary(j->ctx, 1u, &j->dev, &j->spv_len, (const unsigned char **)&j->spv,
                                               NULL, &err);
    assert(bin != NULL && err == CL_SUCCESS);
    const char *src = "__kernel void vec_add_scale(__global float *a) {}";
    cl_program from_source = clCreateProgramWithSource(j->ctx, 1u, &src, NULL, &err);
    assert(from_source != NULL && err == CL_SUCCESS);
    assert(clBuildProgram(from_source, 1u, &j->dev, "", NULL, NULL) == CL_SUCCESS);
    assert(clReleaseProgram(from_source) == CL_SUCCESS);
    assert(clReleaseProgram(bin) == CL_SUCCESS);
    assert(clReleaseProgram(il) == CL_SUCCESS);
    return NULL;
}

/* A rebuild that yields no usable module must not leave the program looking executable. */
static void test_failed_rebuild(cl_device_id dev, const char *mock_clspv_path) {
    char bad[] = "/tmp/garnet_bad_clspv_XXXXXX";
    const int fd = mkstemp(bad);
    assert(fd >= 0);
    static const char script[] =
        "#!/bin/sh\nwhile [ $# -gt 0 ]; do [ \"$1\" = -o ] && printf 'not spir-v, not at all..' > \"$2\"; shift; done\n";
    assert(write(fd, script, sizeof(script) - 1u) == (ssize_t)(sizeof(script) - 1u));
    assert(fchmod(fd, 0755) == 0 && close(fd) == 0);

    cl_int err = 0;
    cl_context ctx = clCreateContext(NULL, 1u, &dev, NULL, NULL, &err);
    const char *src = "__kernel void vec_add_scale() {}";
    cl_program prog = clCreateProgramWithSource(ctx, 1u, &src, NULL, &err);
    setenv("GARNET_OPENCL_CLSPV", mock_clspv_path, 1);
    assert(clBuildProgram(prog, 1u, &dev, "", NULL, NULL) == CL_SUCCESS);
    cl_kernel k = clCreateKernel(prog, "vec_add_scale", &err);
    assert(k != NULL);

    /* While any kernel object is alive the program cannot be rebuilt, and nothing about it changes. */
    setenv("GARNET_OPENCL_CLSPV", bad, 1);
    assert(clBuildProgram(prog, 1u, &dev, "", NULL, NULL) == CL_INVALID_OPERATION);
    assert(clBuildProgram(prog, 1u, &dev, "$(id)", NULL, NULL) == CL_INVALID_OPERATION);
    assert(clCompileProgram(prog, 1u, &dev, "", 0u, NULL, NULL, NULL, NULL) == CL_INVALID_OPERATION);
    cl_build_status built = CL_BUILD_NONE;
    assert(clGetProgramBuildInfo(prog, dev, CL_PROGRAM_BUILD_STATUS, sizeof(built), &built, NULL) == CL_SUCCESS);
    assert(built == CL_BUILD_SUCCESS);
    assert(clCreateKernel(prog, "no_such_kernel", &err) == NULL && err == CL_INVALID_KERNEL_NAME);
    cl_kernel clone = clCloneKernel(k, &err);
    assert(clone != NULL);
    cl_kernel all[1] = { NULL };
    assert(clCreateKernelsInProgram(prog, 1u, all, NULL) == CL_SUCCESS);
    assert(clRetainKernel(k) == CL_SUCCESS && clReleaseKernel(k) == CL_SUCCESS);
    assert(clReleaseKernel(k) == CL_SUCCESS);
    assert(clBuildProgram(prog, 1u, &dev, "", NULL, NULL) == CL_INVALID_OPERATION);
    assert(clReleaseKernel(clone) == CL_SUCCESS);
    assert(clBuildProgram(prog, 1u, &dev, "", NULL, NULL) == CL_INVALID_OPERATION);
    assert(clReleaseKernel(all[0]) == CL_SUCCESS);

    assert(clBuildProgram(prog, 1u, &dev, "", NULL, NULL) == CL_BUILD_PROGRAM_FAILURE);
    unsetenv("GARNET_OPENCL_CLSPV");
    assert(unlink(bad) == 0);

    cl_program_binary_type type = CL_PROGRAM_BINARY_TYPE_EXECUTABLE;
    assert(clGetProgramBuildInfo(prog, dev, CL_PROGRAM_BINARY_TYPE, sizeof(type), &type, NULL) == CL_SUCCESS);
    assert(type == CL_PROGRAM_BINARY_TYPE_NONE);
    assert(clCreateKernel(prog, "vec_add_scale", &err) == NULL && err == CL_INVALID_PROGRAM_EXECUTABLE);

    assert(clReleaseProgram(prog) == CL_SUCCESS);
    assert(clReleaseContext(ctx) == CL_SUCCESS);
    printf("[PASS] test_failed_rebuild\n");
}

static void test_program_create_on_small_stack(cl_device_id dev, const uint8_t *spv_bytes, size_t spv_len,
                                               const char *mock_clspv_path) {
    cl_int err = 0;
    small_stack_job job = { clCreateContext(NULL, 1u, &dev, NULL, NULL, &err), dev, spv_bytes, spv_len };
    assert(job.ctx != NULL);
    pthread_attr_t attr;
    assert(pthread_attr_init(&attr) == 0);
    assert(pthread_attr_setstacksize(&attr, 512u * 1024u) == 0);
    setenv("GARNET_OPENCL_CLSPV", mock_clspv_path, 1);
    pthread_t t;
    assert(pthread_create(&t, &attr, small_stack_create_programs, &job) == 0);
    assert(pthread_join(t, NULL) == 0);
    pthread_attr_destroy(&attr);
    unsetenv("GARNET_OPENCL_CLSPV");
    assert(clReleaseContext(job.ctx) == CL_SUCCESS);
    printf("[PASS] test_program_create_on_small_stack\n");
}

/* NDRange shaping: what actually reaches vkCmdDispatch is read back from the mock ICD. */
static const char *g_fixture_dir;
static garnet_mock_get_dispatches_fn g_get_dispatches;
static garnet_mock_reset_dispatches_fn g_reset_dispatches;

static void load_mock_log(void) {
    void *mock = dlopen(getenv("GARNET_OPENCL_VK_ICD"), RTLD_NOW);
    assert(mock != NULL);
    g_get_dispatches = (garnet_mock_get_dispatches_fn)dlsym(mock, "garnet_mock_get_dispatches");
    g_reset_dispatches = (garnet_mock_reset_dispatches_fn)dlsym(mock, "garnet_mock_reset_dispatches");
    assert(g_get_dispatches != NULL && g_reset_dispatches != NULL);
}

typedef struct nd_fixture {
    cl_context ctx;
    cl_command_queue q;
    cl_program prog;
    cl_kernel kern;
} nd_fixture;

static nd_fixture nd_open_kernel(cl_device_id dev, const char *name, const char *kernel) {
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s.spv", g_fixture_dir, name);
    size_t len = 0u;
    uint8_t *spv = read_file_all(path, &len);
    nd_fixture f;
    cl_int err = 0;
    f.ctx = clCreateContext(NULL, 1u, &dev, NULL, NULL, &err);
    assert(f.ctx != NULL);
    f.q = clCreateCommandQueue(f.ctx, dev, 0u, &err);
    assert(f.q != NULL);
    f.prog = clCreateProgramWithIL(f.ctx, spv, len, &err);
    assert(f.prog != NULL && err == CL_SUCCESS);
    free(spv);
    assert(clBuildProgram(f.prog, 1u, &dev, "", NULL, NULL) == CL_SUCCESS);
    f.kern = clCreateKernel(f.prog, kernel, &err);
    assert(f.kern != NULL && err == CL_SUCCESS);
    g_reset_dispatches();
    return f;
}

static nd_fixture nd_open(cl_device_id dev, const char *name) {
    return nd_open_kernel(dev, name, name);
}

static void nd_close(nd_fixture *f) {
    assert(clReleaseKernel(f->kern) == CL_SUCCESS);
    assert(clReleaseProgram(f->prog) == CL_SUCCESS);
    assert(clReleaseCommandQueue(f->q) == CL_SUCCESS);
    assert(clReleaseContext(f->ctx) == CL_SUCCESS);
}

static cl_int nd_run(nd_fixture *f, cl_uint dim, const size_t *off, const size_t *gws, const size_t *lws) {
    g_reset_dispatches();
    return clEnqueueNDRangeKernel(f->q, f->kern, dim, off, gws, lws, 0u, NULL, NULL);
}

/* The only dispatch of the last enqueue. */
static const garnet_mock_dispatch *nd_one(void) {
    uint32_t n = 0u;
    const garnet_mock_dispatch *d = g_get_dispatches(&n);
    assert(n == 1u);
    return d;
}

static uint32_t nd_dispatch_count(void) {
    uint32_t n = 0u;
    (void)g_get_dispatches(&n);
    return n;
}

static uint32_t spec_of(const garnet_mock_dispatch *d, uint32_t id) {
    uint32_t hits = 0u, value = 0u;
    for (uint32_t i = 0u; i < d->spec_count; ++i) {
        if (d->spec_id[i] == id) {
            value = d->spec_value[i];
            hits++;
        }
    }
    assert(hits == 1u);
    return value;
}

static void expect_groups(const garnet_mock_dispatch *d, uint32_t x, uint32_t y, uint32_t z) {
    assert(d->groups[0] == x && d->groups[1] == y && d->groups[2] == z);
}

static void expect_wg(const garnet_mock_dispatch *d, uint32_t x, uint32_t y, uint32_t z) {
    assert(spec_of(d, 0u) == x && spec_of(d, 1u) == y && spec_of(d, 2u) == z);
}

static void test_work_group_size(cl_device_id dev, const uint8_t *vec_spv, size_t vec_len) {
    nd_fixture f = nd_open(dev, "wg_spec");
    cl_mem buf = clCreateBuffer(f.ctx, CL_MEM_READ_WRITE, 4096u, NULL, NULL);
    assert(clSetKernelArg(f.kern, 0u, sizeof(buf), &buf) == CL_SUCCESS);

    size_t cwg[3] = { 9u, 9u, 9u };
    assert(clGetKernelWorkGroupInfo(f.kern, dev, CL_KERNEL_COMPILE_WORK_GROUP_SIZE, sizeof(cwg), cwg, NULL) ==
           CL_SUCCESS);
    assert(cwg[0] == 0u && cwg[1] == 0u && cwg[2] == 0u);

    const size_t g2[2] = { 64u, 32u };
    const size_t l2[2] = { 8u, 4u };
    assert(nd_run(&f, 2u, NULL, g2, l2) == CL_SUCCESS);
    expect_groups(nd_one(), 8u, 8u, 1u);
    expect_wg(nd_one(), 8u, 4u, 1u);

    const size_t l2b[2] = { 16u, 2u }; /* a new size needs a new pipeline */
    assert(nd_run(&f, 2u, NULL, g2, l2b) == CL_SUCCESS);
    expect_groups(nd_one(), 4u, 16u, 1u);
    expect_wg(nd_one(), 16u, 2u, 1u);

    const size_t g3[3] = { 6u, 10u, 14u };
    const size_t l3[3] = { 2u, 5u, 7u };
    assert(nd_run(&f, 3u, NULL, g3, l3) == CL_SUCCESS);
    expect_groups(nd_one(), 3u, 2u, 2u);
    expect_wg(nd_one(), 2u, 5u, 7u);

    const size_t g1 = 1000u; /* NULL local size: whatever is picked must reach the shader */
    assert(nd_run(&f, 1u, NULL, &g1, NULL) == CL_SUCCESS);
    const garnet_mock_dispatch *d = nd_one();
    assert(spec_of(d, 0u) * d->groups[0] == 1000u && spec_of(d, 1u) == 1u && spec_of(d, 2u) == 1u);

    const size_t l7 = 7u;
    assert(nd_run(&f, 1u, NULL, &g1, &l7) == CL_INVALID_WORK_GROUP_SIZE);
    assert(nd_dispatch_count() == 0u);

    assert(clReleaseMemObject(buf) == CL_SUCCESS);
    nd_close(&f);

    /* A size the application specialised itself is a required size. */
    f = nd_open(dev, "wg_spec");
    buf = clCreateBuffer(f.ctx, CL_MEM_READ_WRITE, 4096u, NULL, NULL);
    assert(clSetKernelArg(f.kern, 0u, sizeof(buf), &buf) == CL_SUCCESS);
    const uint32_t sixteen = 16u;
    assert(clSetProgramSpecializationConstant(f.prog, 0u, sizeof(sixteen), &sixteen) == CL_SUCCESS);
    const size_t g64 = 64u, l8 = 8u;
    assert(nd_run(&f, 1u, NULL, &g64, &l8) == CL_INVALID_WORK_GROUP_SIZE);
    assert(nd_run(&f, 1u, NULL, &g64, NULL) == CL_SUCCESS);
    expect_groups(nd_one(), 4u, 1u, 1u);
    expect_wg(nd_one(), 16u, 1u, 1u);
    assert(clReleaseMemObject(buf) == CL_SUCCESS);
    nd_close(&f);

    /* Sizes fixed in the module. */
    f = nd_open(dev, "wg_fixed");
    assert(clGetKernelWorkGroupInfo(f.kern, dev, CL_KERNEL_COMPILE_WORK_GROUP_SIZE, sizeof(cwg), cwg, NULL) ==
           CL_SUCCESS);
    assert(cwg[0] == 8u && cwg[1] == 4u && cwg[2] == 1u);
    const size_t fg[2] = { 16u, 8u };
    const size_t ok[2] = { 8u, 4u };
    const size_t wrong[2] = { 4u, 4u };
    assert(nd_run(&f, 2u, NULL, fg, ok) == CL_SUCCESS);
    expect_groups(nd_one(), 2u, 2u, 1u);
    assert(nd_run(&f, 2u, NULL, fg, NULL) == CL_SUCCESS);
    expect_groups(nd_one(), 2u, 2u, 1u);
    assert(nd_run(&f, 2u, NULL, fg, wrong) == CL_INVALID_WORK_GROUP_SIZE);
    /* a 1D range cannot satisfy a required height of 4 */
    assert(nd_run(&f, 1u, NULL, fg, ok) == CL_INVALID_WORK_GROUP_SIZE);
    assert(nd_run(&f, 1u, NULL, fg, NULL) == CL_INVALID_WORK_GROUP_SIZE);
    /* NULL local size with a fixed size that does not divide the range: rounding up would run
     * work-items that do not exist. */
    const size_t uneven[2] = { 16u, 6u };
    assert(nd_run(&f, 2u, NULL, uneven, NULL) == CL_INVALID_WORK_GROUP_SIZE);
    assert(nd_dispatch_count() == 0u);
    nd_close(&f);

    /* LocalSize 64,1,1 with a different local_work_size */
    cl_int err = 0;
    cl_context ctx = clCreateContext(NULL, 1u, &dev, NULL, NULL, &err);
    cl_command_queue q = clCreateCommandQueue(ctx, dev, 0u, &err);
    cl_program prog = clCreateProgramWithIL(ctx, vec_spv, vec_len, &err);
    assert(clBuildProgram(prog, 1u, &dev, "", NULL, NULL) == CL_SUCCESS);
    cl_kernel k = clCreateKernel(prog, "vec_add_scale", &err);
    buf = clCreateBuffer(ctx, CL_MEM_READ_WRITE, 1024u, NULL, NULL);
    const uint32_t zero = 0u;
    for (cl_uint a = 0u; a < 3u; ++a) assert(clSetKernelArg(k, a, sizeof(buf), &buf) == CL_SUCCESS);
    assert(clSetKernelArg(k, 3u, sizeof(zero), &zero) == CL_SUCCESS);
    assert(clSetKernelArg(k, 4u, sizeof(zero), &zero) == CL_SUCCESS);
    assert(clSetKernelArg(k, 5u, 256u, NULL) == CL_SUCCESS);
    const size_t g256 = 256u, l32 = 32u;
    assert(clEnqueueNDRangeKernel(q, k, 1u, NULL, &g256, &l32, 0u, NULL, NULL) == CL_INVALID_WORK_GROUP_SIZE);
    assert(clReleaseMemObject(buf) == CL_SUCCESS);
    assert(clReleaseKernel(k) == CL_SUCCESS);
    assert(clReleaseProgram(prog) == CL_SUCCESS);
    assert(clReleaseCommandQueue(q) == CL_SUCCESS);
    assert(clReleaseContext(ctx) == CL_SUCCESS);
    printf("[PASS] test_work_group_size\n");
}

static void test_local_pointer_args(cl_device_id dev) {
    nd_fixture f = nd_open(dev, "local_args");
    cl_uint nargs = 0u;
    assert(clGetKernelInfo(f.kern, CL_KERNEL_NUM_ARGS, sizeof(nargs), &nargs, NULL) == CL_SUCCESS);
    assert(nargs == 2u); /* the in-kernel array is not an argument */

    const size_t four = 4u;
    assert(clSetKernelArg(f.kern, 0u, 100u, NULL) == CL_SUCCESS);
    assert(clSetKernelArg(f.kern, 1u, 160u, NULL) == CL_SUCCESS);
    assert(nd_run(&f, 1u, NULL, &four, &four) == CL_SUCCESS);
    assert(spec_of(nd_one(), 3u) == 25u && spec_of(nd_one(), 4u) == 10u);

    cl_ulong bytes = 0u;
    assert(clGetKernelWorkGroupInfo(f.kern, dev, CL_KERNEL_LOCAL_MEM_SIZE, sizeof(bytes), &bytes, NULL) ==
           CL_SUCCESS);
    assert(bytes == 100u + 160u + 64u);

    assert(clSetKernelArg(f.kern, 0u, 10u, NULL) == CL_SUCCESS); /* rounds up to whole elements */
    assert(nd_run(&f, 1u, NULL, &four, &four) == CL_SUCCESS);
    assert(spec_of(nd_one(), 3u) == 3u && spec_of(nd_one(), 4u) == 10u);

    cl_ulong limit = 0u;
    assert(clGetDeviceInfo(dev, CL_DEVICE_LOCAL_MEM_SIZE, sizeof(limit), &limit, NULL) == CL_SUCCESS);
    assert(clSetKernelArg(f.kern, 0u, (size_t)limit, NULL) == CL_SUCCESS); /* plus argument 1 is too much */
    assert(nd_run(&f, 1u, NULL, &four, &four) == CL_OUT_OF_RESOURCES);
    assert(nd_dispatch_count() == 0u);
    nd_close(&f);
    printf("[PASS] test_local_pointer_args\n");
}

/* OpenCL 2.1+: a NULL or zero global size completes like a marker and runs nothing. */
static void test_empty_ndrange(cl_device_id dev) {
    nd_fixture f = nd_open(dev, "wg_spec");
    const size_t zero2[2] = { 64u, 0u };
    assert(nd_run(&f, 2u, NULL, zero2, NULL) == CL_INVALID_KERNEL_ARGS);
    cl_mem buf = clCreateBuffer(f.ctx, CL_MEM_READ_WRITE, 64u, NULL, NULL);
    assert(clSetKernelArg(f.kern, 0u, sizeof(buf), &buf) == CL_SUCCESS);
    assert(nd_run(&f, 2u, NULL, zero2, NULL) == CL_SUCCESS);
    assert(nd_dispatch_count() == 0u);
    cl_event ev = NULL;
    assert(clEnqueueNDRangeKernel(f.q, f.kern, 1u, NULL, NULL, NULL, 0u, NULL, &ev) == CL_SUCCESS);
    cl_command_type type = 0u;
    cl_int status = -1;
    assert(clGetEventInfo(ev, CL_EVENT_COMMAND_TYPE, sizeof(type), &type, NULL) == CL_SUCCESS);
    assert(clGetEventInfo(ev, CL_EVENT_COMMAND_EXECUTION_STATUS, sizeof(status), &status, NULL) == CL_SUCCESS);
    assert(type == CL_COMMAND_NDRANGE_KERNEL && status == CL_COMPLETE);
    assert(nd_dispatch_count() == 0u);
    assert(clReleaseEvent(ev) == CL_SUCCESS);
    assert(clReleaseMemObject(buf) == CL_SUCCESS);
    nd_close(&f);
    printf("[PASS] test_empty_ndrange\n");
}

/* NULL is a legal value for a __global or __constant pointer argument. */
static void test_null_buffer_arg(cl_device_id dev) {
    nd_fixture f = nd_open(dev, "wg_spec");
    cl_mem none = NULL;
    const size_t g = 8u;
    for (int pass = 0; pass < 2; ++pass) {
        assert(clSetKernelArg(f.kern, 0u, sizeof(cl_mem), pass ? NULL : &none) == CL_SUCCESS);
        assert(nd_run(&f, 1u, NULL, &g, NULL) == CL_SUCCESS);
        assert(nd_one()->binding0_range > 0u); /* the descriptor still has to be valid */
    }
    nd_close(&f);
    printf("[PASS] test_null_buffer_arg\n");
}

static void expect_push3(const garnet_mock_dispatch *d, uint32_t offset, uint32_t x, uint32_t y, uint32_t z) {
    uint32_t v[3];
    assert(offset + sizeof(v) <= d->push_size);
    memcpy(v, d->push + offset, sizeof(v));
    assert(v[0] == x && v[1] == y && v[2] == z);
}

static void test_global_offset(cl_device_id dev) {
    nd_fixture f = nd_open(dev, "ndrange");
    cl_uint nargs = 0u;
    assert(clGetKernelInfo(f.kern, CL_KERNEL_NUM_ARGS, sizeof(nargs), &nargs, NULL) == CL_SUCCESS);
    assert(nargs == 2u); /* the runtime-filled push constants are not arguments */
    cl_mem buf = clCreateBuffer(f.ctx, CL_MEM_READ_WRITE, 64u, NULL, NULL);
    const uint32_t scalar = 0xABCD1234u;
    assert(clSetKernelArg(f.kern, 0u, sizeof(buf), &buf) == CL_SUCCESS);
    assert(clSetKernelArg(f.kern, 1u, sizeof(scalar), &scalar) == CL_SUCCESS);

    const size_t off[2] = { 5u, 7u };
    const size_t gws[2] = { 64u, 32u };
    const size_t lws[2] = { 8u, 4u };
    assert(nd_run(&f, 2u, off, gws, lws) == CL_SUCCESS);
    const garnet_mock_dispatch *d = nd_one();
    expect_groups(d, 8u, 8u, 1u);
    uint32_t user = 0u;
    memcpy(&user, d->push, sizeof(user));
    assert(user == scalar);
    expect_push3(d, 16u, 5u, 7u, 0u);  /* global offset */
    expect_push3(d, 32u, 8u, 4u, 1u);  /* enqueued local size */
    expect_push3(d, 48u, 64u, 32u, 1u); /* global size */
    expect_push3(d, 64u, 5u, 7u, 0u);  /* region offset: carries the global offset */
    expect_push3(d, 80u, 8u, 8u, 1u);  /* number of work-groups */
    expect_push3(d, 96u, 0u, 0u, 0u);  /* region group offset */
    assert(spec_of(d, 5u) == 2u);      /* work dimension */

    const size_t huge = (size_t)UINT32_MAX + 1u, four = 4u;
    assert(nd_run(&f, 1u, &huge, &four, &four) == CL_INVALID_GLOBAL_OFFSET);
    assert(clReleaseMemObject(buf) == CL_SUCCESS);
    nd_close(&f);

    f = nd_open(dev, "offset_spec");
    const size_t nine = 9u, ten = 10u, g8 = 8u;
    assert(nd_run(&f, 1u, &nine, &g8, NULL) == CL_SUCCESS);
    assert(spec_of(nd_one(), 6u) == 9u && spec_of(nd_one(), 7u) == 0u && spec_of(nd_one(), 8u) == 0u);
    assert(nd_run(&f, 1u, &ten, &g8, NULL) == CL_SUCCESS);
    assert(spec_of(nd_one(), 6u) == 10u);
    assert(nd_run(&f, 1u, NULL, &g8, NULL) == CL_SUCCESS);
    assert(spec_of(nd_one(), 6u) == 0u);
    nd_close(&f);

    f = nd_open(dev, "region_only");
    assert(nd_run(&f, 1u, &nine, &g8, NULL) == CL_SUCCESS);
    expect_push3(nd_one(), 0u, 9u, 0u, 0u);
    nd_close(&f);

    /* A module with no way to receive the offset is refused, not run at offset 0. */
    f = nd_open(dev, "wg_spec");
    buf = clCreateBuffer(f.ctx, CL_MEM_READ_WRITE, 64u, NULL, NULL);
    assert(clSetKernelArg(f.kern, 0u, sizeof(buf), &buf) == CL_SUCCESS);
    const size_t zero = 0u;
    assert(nd_run(&f, 1u, &nine, &g8, NULL) == CL_INVALID_GLOBAL_OFFSET);
    assert(nd_dispatch_count() == 0u);
    assert(nd_run(&f, 1u, &zero, &g8, NULL) == CL_SUCCESS);
    assert(clReleaseMemObject(buf) == CL_SUCCESS);
    nd_close(&f);
    printf("[PASS] test_global_offset\n");
}

/* The mock device takes at most 65535 groups per dimension. Each part of a larger range must see
 * the whole range's values and its own position in it. */
static void test_split_dispatch(cl_device_id dev) {
    nd_fixture f = nd_open(dev, "ndrange");
    cl_mem buf = clCreateBuffer(f.ctx, CL_MEM_READ_WRITE, 64u, NULL, NULL);
    const uint32_t scalar = 77u;
    assert(clSetKernelArg(f.kern, 0u, sizeof(buf), &buf) == CL_SUCCESS);
    assert(clSetKernelArg(f.kern, 1u, sizeof(scalar), &scalar) == CL_SUCCESS);

    const size_t off[2] = { 3u, 10u };
    const size_t gws[2] = { 16u, 400000u };
    const size_t lws[2] = { 8u, 2u };
    assert(nd_run(&f, 2u, off, gws, lws) == CL_SUCCESS);
    uint32_t n = 0u;
    const garnet_mock_dispatch *d = g_get_dispatches(&n);
    assert(n == 4u);
    for (uint32_t i = 0u; i < n; ++i) {
        expect_groups(&d[i], 2u, i < 3u ? 65535u : 200000u - 3u * 65535u, 1u);
        expect_wg(&d[i], 8u, 2u, 1u);
        uint32_t user = 0u;
        memcpy(&user, d[i].push, sizeof(user));
        assert(user == scalar);
        expect_push3(&d[i], 16u, 3u, 10u, 0u);
        expect_push3(&d[i], 48u, 16u, 400000u, 1u);
        expect_push3(&d[i], 64u, 3u, 10u + i * 65535u * 2u, 0u);
        expect_push3(&d[i], 80u, 2u, 200000u, 1u);
        expect_push3(&d[i], 96u, 0u, i * 65535u, 0u);
    }

    const size_t g3[3] = { 70000u, 1u, 65536u };
    const size_t ones[3] = { 1u, 1u, 1u };
    assert(nd_run(&f, 3u, NULL, g3, ones) == CL_SUCCESS);
    d = g_get_dispatches(&n);
    assert(n == 4u);
    for (uint32_t i = 0u; i < n; ++i) { /* x varies fastest */
        const uint32_t x = (i % 2u) * 65535u, z = (i / 2u) * 65535u;
        expect_groups(&d[i], x ? 70000u - 65535u : 65535u, 1u, z ? 1u : 65535u);
        expect_push3(&d[i], 64u, x, 0u, z);
        expect_push3(&d[i], 96u, x, 0u, z);
        expect_push3(&d[i], 80u, 70000u, 1u, 65536u);
    }

    /* More parts than one submission records. */
    const size_t vast[3] = { 65535u * 300u, 65535u * 300u, 1u };
    assert(nd_run(&f, 3u, NULL, vast, ones) == CL_OUT_OF_RESOURCES);
    assert(nd_dispatch_count() == 0u);
    assert(clReleaseMemObject(buf) == CL_SUCCESS);
    nd_close(&f);

    /* Modules that could not tell the parts apart are refused. */
    const size_t big = 200000u, one = 1u;
    f = nd_open(dev, "wg_spec");
    buf = clCreateBuffer(f.ctx, CL_MEM_READ_WRITE, 64u, NULL, NULL);
    assert(clSetKernelArg(f.kern, 0u, sizeof(buf), &buf) == CL_SUCCESS);
    assert(nd_run(&f, 1u, NULL, &big, &one) == CL_INVALID_GLOBAL_WORK_SIZE);
    assert(nd_dispatch_count() == 0u);
    assert(nd_run(&f, 1u, NULL, &big, NULL) == CL_SUCCESS); /* a chosen local size stays under the limit */
    assert(nd_one()->groups[0] <= 65535u);
    assert(clReleaseMemObject(buf) == CL_SUCCESS);
    nd_close(&f);

    f = nd_open(dev, "num_groups");
    assert(nd_run(&f, 1u, NULL, &big, &one) == CL_INVALID_GLOBAL_WORK_SIZE);
    assert(nd_dispatch_count() == 0u);
    nd_close(&f);
    printf("[PASS] test_split_dispatch\n");
}

/* 6. Optional clCreateProgramWithSource & external clspv compiler hook */
static void test_source_compiler_hook(cl_platform_id plat, cl_device_id dev, const char *mock_clspv_path) {
    cl_int err = 0;
    const cl_context_properties props[] = { CL_CONTEXT_PLATFORM, (cl_context_properties)(intptr_t)plat, 0 };
    cl_context ctx = clCreateContext(props, 1u, &dev, NULL, NULL, &err);
    assert(ctx != NULL);

    const char *src = "__kernel void vec_add_scale(__global float *a, __global float *b, __global float *c) {}";
    cl_program prog = clCreateProgramWithSource(ctx, 1u, &src, NULL, &err);
    assert(prog != NULL && err == CL_SUCCESS);

    /* Reject shell metacharacters in build options unconditionally */
    assert(clBuildProgram(prog, 1u, &dev, "-DTEST=1; rm -rf /", NULL, NULL) == CL_INVALID_BUILD_OPTIONS);
    assert(clBuildProgram(prog, 1u, &dev, "$(id)", NULL, NULL) == CL_INVALID_BUILD_OPTIONS);
    assert(clBuildProgram(prog, 1u, &dev, "-I../../etc", NULL, NULL) == CL_INVALID_BUILD_OPTIONS);
    assert(clBuildProgram(prog, 1u, &dev, "-I ../../etc", NULL, NULL) == CL_INVALID_BUILD_OPTIONS);
    assert(clBuildProgram(prog, 1u, &dev, "-DA(x)=1", NULL, NULL) == CL_INVALID_BUILD_OPTIONS);
    assert(clBuildProgram(prog, 1u, &dev, "-DA=1 -D", NULL, NULL) == CL_INVALID_BUILD_OPTIONS);
    /* Needs CL_FP_CORRECTLY_ROUNDED_DIVIDE_SQRT, which the device does not report. */
    assert(clBuildProgram(prog, 1u, &dev, "-cl-fp32-correctly-rounded-divide-sqrt", NULL, NULL) ==
           CL_INVALID_BUILD_OPTIONS);

    /* Unavailable compiler fails closed with CL_COMPILER_NOT_AVAILABLE + build log */
    setenv("GARNET_OPENCL_CLSPV", "/nonexistent/clspv", 1);
    assert(clBuildProgram(prog, 1u, &dev, "-cl-std=CL3.0 -DGAIN=2", NULL, NULL) == CL_COMPILER_NOT_AVAILABLE);
    char log[512];
    assert(clGetProgramBuildInfo(prog, dev, CL_PROGRAM_BUILD_LOG, sizeof(log), log, NULL) == CL_SUCCESS);
    assert(strstr(log, "/Library/Application Support/Garnet/bin/clspv") != NULL);
    assert(strstr(log, "GARNET_CLSPV") == NULL);

    /* Valid external clspv script succeeds cleanly via GARNET_OPENCL_CLSPV, GARNET_CLSPV, and PATH */
    setenv("GARNET_OPENCL_CLSPV", mock_clspv_path, 1);
    assert(clBuildProgram(prog, 1u, &dev, "-cl-std=CL3.0 -cl-mad-enable -D FACTOR=(1+1) -I inc -cl-strict-aliasing", NULL, NULL) == CL_SUCCESS);
    cl_kernel k = clCreateKernel(prog, "vec_add_scale", &err);
    assert(k != NULL && err == CL_SUCCESS);
    assert(clReleaseKernel(k) == CL_SUCCESS);

    unsetenv("GARNET_OPENCL_CLSPV");

    /* GARNET_CLSPV explicit override (fail-closed on bad path, succeeds on valid path) */
    cl_program prog_env = clCreateProgramWithSource(ctx, 1u, &src, NULL, &err);
    assert(prog_env != NULL && err == CL_SUCCESS);
    setenv("GARNET_CLSPV", "/nonexistent/clspv", 1);
    assert(clBuildProgram(prog_env, 1u, &dev, "-cl-std=CL3.0", NULL, NULL) == CL_COMPILER_NOT_AVAILABLE);
    setenv("GARNET_CLSPV", mock_clspv_path, 1);
    assert(clBuildProgram(prog_env, 1u, &dev, "-cl-std=CL3.0 -DFACTOR=3", NULL, NULL) == CL_SUCCESS);
    unsetenv("GARNET_CLSPV");
    assert(clReleaseProgram(prog_env) == CL_SUCCESS);

    /* PATH lookup resolves clspv without hardcoded /usr/local/bin/clspv */
    cl_program prog_path = clCreateProgramWithSource(ctx, 1u, &src, NULL, &err);
    assert(prog_path != NULL && err == CL_SUCCESS);
    char path_dir[] = "/tmp/garnet_clspv_dir_XXXXXX";
    assert(mkdtemp(path_dir) != NULL);
    char link_path[512];
    snprintf(link_path, sizeof(link_path), "%s/clspv", path_dir);
    assert(symlink(mock_clspv_path, link_path) == 0);
    const char *old_path = getenv("PATH");
    char *saved_path = old_path ? strdup(old_path) : NULL;
    char new_path[4096];
    snprintf(new_path, sizeof(new_path), "%s%s%s", path_dir, (saved_path && saved_path[0]) ? ":" : "",
             saved_path ? saved_path : "");
    setenv("PATH", new_path, 1);
    assert(clBuildProgram(prog_path, 1u, &dev, "-cl-std=CL3.0 -DFACTOR=4", NULL, NULL) == CL_SUCCESS);
    if (saved_path) {
        setenv("PATH", saved_path, 1);
        free(saved_path);
    } else {
        unsetenv("PATH");
    }
    unlink(link_path);
    rmdir(path_dir);
    assert(clReleaseProgram(prog_path) == CL_SUCCESS);

    assert(clReleaseProgram(prog) == CL_SUCCESS);
    assert(clReleaseContext(ctx) == CL_SUCCESS);
    printf("[PASS] test_source_compiler_hook\n");
}

static const garnet_mock_descriptor *find_descriptor(const garnet_mock_dispatch *d, uint32_t set, uint32_t binding) {
    for (uint32_t i = 0u; i < d->descriptor_count; ++i) {
        if (d->descriptors[i].set == set && d->descriptors[i].binding == binding) return &d->descriptors[i];
    }
    return NULL;
}

static void expect_descriptor(const garnet_mock_dispatch *d, uint32_t set, uint32_t binding, uint32_t type) {
    const garnet_mock_descriptor *e = find_descriptor(d, set, binding);
    assert(e != NULL && e->type == type);
}

static void expect_arg_name(cl_kernel k, cl_uint index, const char *name) {
    char got[64] = "";
    assert(clGetKernelArgInfo(k, index, CL_KERNEL_ARG_NAME, sizeof(got), got, NULL) == CL_SUCCESS);
    assert(strcmp(got, name) == 0);
}

static void count_notification(cl_program program, void *user_data) {
    (void)program;
    ++*(int *)user_data;
}

static void test_reflected_arguments(cl_device_id dev) {
    /* VkDescriptorType values */
    const uint32_t sampler_type = 0u, sampled_type = 2u, storage_image_type = 3u, uniform_type = 6u,
                   storage_type = 7u;

    nd_fixture f = nd_open_kernel(dev, "reflect", "first");
    cl_uint nargs = 0u;
    assert(clGetKernelInfo(f.kern, CL_KERNEL_NUM_ARGS, sizeof(nargs), &nargs, NULL) == CL_SUCCESS);
    assert(nargs == 6u);
    expect_arg_name(f.kern, 0u, "out");
    expect_arg_name(f.kern, 2u, "scale");
    expect_arg_name(f.kern, 3u, "bias");
    expect_arg_name(f.kern, 4u, "scratch");

    cl_mem buf = clCreateBuffer(f.ctx, CL_MEM_READ_WRITE, 256u, NULL, NULL);
    const cl_uint scale = 7u, ignored = 0u;
    const float bias = 1.5f;
    const size_t one = 1u;
    assert(clSetKernelArg(f.kern, 0u, sizeof(buf), &buf) == CL_SUCCESS);
    assert(clSetKernelArg(f.kern, 2u, sizeof(scale), &scale) == CL_SUCCESS);
    assert(clSetKernelArg(f.kern, 3u, sizeof(bias), &bias) == CL_SUCCESS);
    assert(clSetKernelArg(f.kern, 4u, 64u, NULL) == CL_SUCCESS);
    cl_uint params[50]; /* a struct passed by value */
    for (cl_uint i = 0u; i < 50u; ++i) params[i] = 100u + i;
    assert(clSetKernelArg(f.kern, 5u, sizeof(params), params) == CL_SUCCESS);
    /* the compiler dropped argument 1; it still has to be set, as any argument does */
    assert(nd_run(&f, 1u, NULL, &one, NULL) == CL_INVALID_KERNEL_ARGS);
    assert(clSetKernelArg(f.kern, 1u, sizeof(ignored), &ignored) == CL_SUCCESS);
    assert(nd_run(&f, 1u, NULL, &one, NULL) == CL_SUCCESS);
    const garnet_mock_dispatch *d = nd_one();
    assert(d->descriptor_count == 2u);
    expect_descriptor(d, 0u, 0u, storage_type);
    expect_descriptor(d, 0u, 1u, storage_type);
    assert(find_descriptor(d, 0u, 0u)->range == 256u);
    const uint8_t *pod = find_descriptor(d, 0u, 1u)->head;
    assert(memcmp(pod, &bias, 4u) == 0 && memcmp(pod + 4u, &scale, 4u) == 0);
    assert(memcmp(pod + 8u, params, sizeof(find_descriptor(d, 0u, 1u)->head) - 8u) == 0);
    assert(find_descriptor(d, 0u, 1u)->range == 208u);
    assert(spec_of(d, 3u) == 16u);

    cl_int err = 0;
    cl_kernel second = clCreateKernel(f.prog, "second", &err);
    assert(second != NULL);
    assert(clGetKernelInfo(second, CL_KERNEL_NUM_ARGS, sizeof(nargs), &nargs, NULL) == CL_SUCCESS);
    assert(nargs == 6u);
    static const char *const names[] = { "src", "samp", "dst", "table", "count", "dir" };
    for (cl_uint a = 0u; a < 6u; ++a) expect_arg_name(second, a, names[a]);
    cl_kernel_arg_access_qualifier access = 0u;
    assert(clGetKernelArgInfo(second, 0u, CL_KERNEL_ARG_ACCESS_QUALIFIER, sizeof(access), &access, NULL) ==
           CL_SUCCESS);
    assert(access == CL_KERNEL_ARG_ACCESS_READ_ONLY);

    const cl_image_format fmt = { CL_RGBA, CL_UNORM_INT8 };
    cl_image_desc desc;
    memset(&desc, 0, sizeof(desc));
    desc.image_type = CL_MEM_OBJECT_IMAGE2D;
    desc.image_width = 4u;
    desc.image_height = 4u;
    cl_mem src = clCreateImage(f.ctx, CL_MEM_READ_ONLY, &fmt, &desc, NULL, &err);
    assert(src != NULL);
    cl_mem dst = clCreateImage(f.ctx, CL_MEM_WRITE_ONLY, &fmt, &desc, NULL, &err);
    assert(dst != NULL);
    cl_sampler samp = clCreateSampler(f.ctx, CL_FALSE, CL_ADDRESS_CLAMP, CL_FILTER_NEAREST, &err);
    assert(samp != NULL);
    const cl_uint count = 9u;
    const cl_uint dir[4] = { 1u, 2u, 3u, 4u }; /* a uint3 argument is passed as four components */
    assert(clSetKernelArg(second, 0u, sizeof(src), &src) == CL_SUCCESS);
    assert(clSetKernelArg(second, 1u, sizeof(samp), &samp) == CL_SUCCESS);
    assert(clSetKernelArg(second, 2u, sizeof(dst), &dst) == CL_SUCCESS);
    assert(clSetKernelArg(second, 3u, sizeof(buf), &buf) == CL_SUCCESS);
    assert(clSetKernelArg(second, 4u, sizeof(count), &count) == CL_SUCCESS);
    assert(clSetKernelArg(second, 5u, 8u, dir) == CL_INVALID_ARG_SIZE);
    assert(clSetKernelArg(second, 5u, sizeof(dir), dir) == CL_SUCCESS);
    g_reset_dispatches();
    assert(clEnqueueNDRangeKernel(f.q, second, 1u, NULL, &one, NULL, 0u, NULL, NULL) == CL_SUCCESS);
    d = nd_one();
    assert(d->descriptor_count == 5u);
    expect_descriptor(d, 1u, 0u, sampled_type);
    expect_descriptor(d, 1u, 1u, sampler_type);
    expect_descriptor(d, 1u, 2u, storage_image_type);
    expect_descriptor(d, 0u, 0u, uniform_type);
    expect_descriptor(d, 1u, 3u, uniform_type);
    assert(memcmp(find_descriptor(d, 1u, 3u)->head, dir, 12u) == 0);
    assert(d->push_size == 4u && memcmp(d->push, &count, 4u) == 0);

    assert(clReleaseSampler(samp) == CL_SUCCESS);
    assert(clReleaseMemObject(dst) == CL_SUCCESS);
    assert(clReleaseMemObject(src) == CL_SUCCESS);
    assert(clReleaseMemObject(buf) == CL_SUCCESS);
    assert(clReleaseKernel(second) == CL_SUCCESS);
    nd_close(&f);

    /* A damaged module is parsed or rejected, never read out of bounds. */
    char fuzz_path[1024];
    snprintf(fuzz_path, sizeof(fuzz_path), "%s/reflect.spv", g_fixture_dir);
    size_t fuzz_len = 0u;
    uint8_t *good = read_file_all(fuzz_path, &fuzz_len);
    garnet_spv_module *module = (garnet_spv_module *)malloc(sizeof(*module));
    assert(module != NULL);
    for (size_t w = 5u; w < fuzz_len / 4u; ++w) {
        static const uint32_t values[] = { 0u, 1u, 7u, 63u, 65u, 0x7FFFFFFFu, 0xFFFFFFFFu };
        uint32_t saved;
        memcpy(&saved, good + w * 4u, 4u);
        for (size_t v = 0u; v < sizeof(values) / sizeof(values[0]); ++v) {
            memcpy(good + w * 4u, &values[v], 4u);
            (void)garnet_spv_parse(good, fuzz_len, module);
        }
        memcpy(good + w * 4u, &saved, 4u);
    }
    free(module);
    free(good);

    /* reqd_work_group_size known only from reflection */
    f = nd_open(dev, "reflect_reqd");
    size_t cwg[3] = { 0u, 0u, 0u };
    assert(clGetKernelWorkGroupInfo(f.kern, dev, CL_KERNEL_COMPILE_WORK_GROUP_SIZE, sizeof(cwg), cwg, NULL) ==
           CL_SUCCESS);
    assert(cwg[0] == 8u && cwg[1] == 4u && cwg[2] == 1u);
    const size_t fit[2] = { 16u, 8u }, other[2] = { 4u, 4u };
    assert(nd_run(&f, 2u, NULL, fit, other) == CL_INVALID_WORK_GROUP_SIZE);
    assert(nd_run(&f, 2u, NULL, fit, NULL) == CL_SUCCESS);
    expect_wg(nd_one(), 8u, 4u, 1u);
    nd_close(&f);

    /* Reflection the runtime cannot honour: the module is refused with a reason, never run. */
    char path[1024];
    snprintf(path, sizeof(path), "%s/reflect_refused.spv", g_fixture_dir);
    size_t len = 0u;
    uint8_t *spv = read_file_all(path, &len);
    cl_context ctx = clCreateContext(NULL, 1u, &dev, NULL, NULL, &err);
    cl_program prog = clCreateProgramWithIL(ctx, spv, len, &err);
    assert(prog != NULL && err == CL_SUCCESS);
    free(spv);
    int notified = 0; /* every failed build reports through the callback */
    assert(clBuildProgram(prog, 1u, &dev, "", count_notification, &notified) == CL_BUILD_PROGRAM_FAILURE);
    assert(notified == 1);
    char log[512] = "";
    assert(clGetProgramBuildInfo(prog, dev, CL_PROGRAM_BUILD_LOG, sizeof(log), log, NULL) == CL_SUCCESS);
    assert(strstr(log, "ConstantDataStorageBuffer") != NULL);
    assert(clCreateKernel(prog, "reflect_refused", &err) == NULL && err == CL_INVALID_PROGRAM_EXECUTABLE);
    assert(clReleaseProgram(prog) == CL_SUCCESS);
    assert(clReleaseContext(ctx) == CL_SUCCESS);
    printf("[PASS] test_reflected_arguments\n");
}

/* A build of `spv` must fail and say why. */
static void expect_refused(cl_device_id dev, const uint8_t *spv, size_t len, const char *reason) {
    cl_int err = 0;
    cl_context ctx = clCreateContext(NULL, 1u, &dev, NULL, NULL, &err);
    cl_program prog = clCreateProgramWithIL(ctx, spv, len, &err);
    assert(prog != NULL && err == CL_SUCCESS);
    assert(clBuildProgram(prog, 1u, &dev, "", NULL, NULL) == CL_BUILD_PROGRAM_FAILURE);
    char log[512] = "";
    assert(clGetProgramBuildInfo(prog, dev, CL_PROGRAM_BUILD_LOG, sizeof(log), log, NULL) == CL_SUCCESS);
    assert(strstr(log, reason) != NULL);
    assert(clReleaseProgram(prog) == CL_SUCCESS);
    assert(clReleaseContext(ctx) == CL_SUCCESS);
}

/* The value word of the OpConstant holding `value`; the fixture uses each such constant for one thing. */
static uint8_t *constant_word(uint8_t *spv, size_t len, uint32_t value) {
    for (size_t w = 5u; w < len / 4u;) {
        uint32_t inst = 0u, found = 0u;
        memcpy(&inst, spv + w * 4u, 4u);
        if ((inst & 0xFFFFu) == 43u && (inst >> 16u) == 4u) {
            memcpy(&found, spv + (w + 3u) * 4u, 4u);
            if (found == value) return spv + (w + 3u) * 4u;
        }
        assert((inst >> 16u) != 0u);
        w += inst >> 16u;
    }
    assert(!"constant not found");
    return NULL;
}

static void test_dispatch_table(cl_platform_id platform, cl_device_id dev) {
    /* the ICD loader calls through the table without looking: an empty slot is a crash */
    void *const *slots = *(void *const **)platform;
    for (size_t i = 0u; i < sizeof(cl_icd_dispatch) / sizeof(void *); ++i) {
        if (!slots[i]) fprintf(stderr, "empty dispatch slot %zu\n", i);
        assert(slots[i] != NULL);
    }

    cl_int err = 0;
    cl_context ctx = clCreateContext(NULL, 1u, &dev, NULL, NULL, &err);
    cl_command_queue q = clCreateCommandQueue(ctx, dev, 0u, &err);
    const cl_device_partition_property split[] = { 0x1086 /* equally */, 1, 0 };
    cl_uint count = 7u;
    assert(clCreateSubDevices(dev, split, 0u, NULL, &count) == CL_INVALID_VALUE);
    assert(clCreateSubDevices(NULL, split, 0u, NULL, &count) == CL_INVALID_DEVICE);
    err = 0;
    assert(clCreateProgramWithBuiltInKernels(ctx, 1u, &dev, "none", &err) == NULL && err == CL_INVALID_VALUE);
    err = 0;
    assert(clCreatePipe(ctx, 0u, 4u, 4u, NULL, &err) == NULL && err == CL_INVALID_OPERATION);
    assert(clSVMAlloc(ctx, 0u, 64u, 0u) == NULL);
    clSVMFree(ctx, NULL);

    cl_event ev = NULL;
    assert(clEnqueueMarker(q, NULL) == CL_INVALID_VALUE);
    assert(clEnqueueMarker(q, &ev) == CL_SUCCESS && ev != NULL);
    assert(clEnqueueWaitForEvents(q, 1u, &ev) == CL_SUCCESS);
    assert(clEnqueueWaitForEvents(q, 0u, NULL) == CL_INVALID_VALUE);
    assert(clEnqueueBarrier(q) == CL_SUCCESS);
    assert(clSetCommandQueueProperty(q, CL_QUEUE_PROFILING_ENABLE, CL_TRUE, NULL) == CL_INVALID_OPERATION);
    assert(clReleaseEvent(ev) == CL_SUCCESS);
    const cl_image_format r8 = { CL_R, CL_UNSIGNED_INT8 };
    cl_mem flat = clCreateImage2D(ctx, CL_MEM_READ_WRITE, &r8, 4u, 2u, 0u, NULL, &err);
    cl_mem deep = clCreateImage3D(ctx, CL_MEM_READ_WRITE, &r8, 4u, 2u, 3u, 0u, 0u, NULL, &err);
    size_t depth = 0u;
    assert(flat != NULL && deep != NULL);
    assert(clGetImageInfo(deep, CL_IMAGE_DEPTH, sizeof(depth), &depth, NULL) == CL_SUCCESS && depth == 3u);
    assert(clReleaseMemObject(flat) == CL_SUCCESS && clReleaseMemObject(deep) == CL_SUCCESS);
    assert(clReleaseCommandQueue(q) == CL_SUCCESS && clReleaseContext(ctx) == CL_SUCCESS);
    printf("[PASS] test_dispatch_table\n");
}

/* fills one texel and compares its bytes */
static void expect_fill(cl_context ctx, cl_command_queue q, cl_channel_order order, cl_channel_type type,
                        const void *color, const void *want, size_t bytes) {
    const cl_image_format fmt = { order, type };
    const size_t zero[3] = { 0u, 0u, 0u }, one[3] = { 1u, 1u, 1u };
    cl_mem img = clCreateImage2D(ctx, CL_MEM_READ_WRITE, &fmt, 2u, 2u, 0u, NULL, NULL);
    assert(img != NULL);
    uint8_t got[16] = { 0 };
    assert(clEnqueueFillImage(q, img, color, zero, one, 0u, NULL, NULL) == CL_SUCCESS);
    assert(clEnqueueReadImage(q, img, CL_TRUE, zero, one, 0u, 0u, got, 0u, NULL, NULL) == CL_SUCCESS);
    assert(memcmp(got, want, bytes) == 0);
    assert(clReleaseMemObject(img) == CL_SUCCESS);
}

static void test_image_commands(cl_device_id dev) {
    cl_int err = 0;
    cl_context ctx = clCreateContext(NULL, 1u, &dev, NULL, NULL, &err);
    cl_command_queue q = clCreateCommandQueue(ctx, dev, 0u, &err);
    assert(ctx != NULL && q != NULL);

    const float color[4] = { 0.5f, 2.0f, -1.0f, 1.0f };
    expect_fill(ctx, q, CL_RGBA, CL_UNORM_INT8, color, (const uint8_t[]){ 128, 255, 0, 255 }, 4u);
    expect_fill(ctx, q, CL_BGRA, CL_UNORM_INT8, color, (const uint8_t[]){ 0, 255, 128, 255 }, 4u);
    expect_fill(ctx, q, CL_RG, CL_FLOAT, color, color, 8u);
    const float halves[4] = { 1.0f, 65536.0f, 0x1.8p-24f, -0x1.ff8p-15f };
    expect_fill(ctx, q, CL_RGBA, CL_HALF_FLOAT, halves, (const uint16_t[]){ 0x3c00, 0x7c00, 0x0002, 0x83ff }, 8u);
    const cl_int ints[4] = { -200, 100, 300, -1 };
    expect_fill(ctx, q, CL_RGBA, CL_SIGNED_INT8, ints, (const int8_t[]){ -128, 100, 127, -1 }, 4u);
    expect_fill(ctx, q, CL_RGBA, CL_SIGNED_INT32, ints, ints, 16u);
    const cl_uint uints[4] = { 300u, 7u, 0u, 255u };
    expect_fill(ctx, q, CL_RGBA, CL_UNSIGNED_INT8, uints, (const uint8_t[]){ 255, 7, 0, 255 }, 4u);

    /* 4x3x2, texel value = its index + 1 */
    const cl_image_format r32 = { CL_R, CL_UNSIGNED_INT32 };
    cl_uint texels[24], got[24];
    for (cl_uint i = 0u; i < 24u; ++i) texels[i] = i + 1u;
    cl_mem img = clCreateImage3D(ctx, CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR, &r32, 4u, 3u, 2u, 0u, 0u, texels, &err);
    assert(img != NULL);
    uint8_t zeros[512] = { 0 };
    cl_mem buf = clCreateBuffer(ctx, CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR, sizeof(zeros), zeros, &err);
    const size_t at[3] = { 1u, 1u, 0u }, box[3] = { 2u, 2u, 2u };
    const cl_uint boxed[8] = { 6u, 7u, 10u, 11u, 18u, 19u, 22u, 23u };
    for (size_t offset = 32u; offset <= 33u; ++offset) { /* Vulkan cannot copy to the second offset directly */
        assert(clEnqueueCopyImageToBuffer(q, img, buf, at, box, offset, 0u, NULL, NULL) == CL_SUCCESS);
        assert(clEnqueueReadBuffer(q, buf, CL_TRUE, offset, sizeof(boxed), got, 0u, NULL, NULL) == CL_SUCCESS);
        assert(memcmp(got, boxed, sizeof(boxed)) == 0);
    }
    assert(clEnqueueCopyImageToBuffer(q, img, buf, at, box, sizeof(zeros) - 31u, 0u, NULL, NULL) == CL_INVALID_VALUE);
    const cl_buffer_region upper = { 256u, 64u };
    cl_mem sub = clCreateSubBuffer(buf, 0u, CL_BUFFER_CREATE_TYPE_REGION, &upper, &err);
    assert(sub != NULL);
    const cl_uint fresh[8] = { 91u, 92u, 93u, 94u, 95u, 96u, 97u, 98u };
    const size_t zero[3] = { 0u, 0u, 0u }, all[3] = { 4u, 3u, 2u };
    for (size_t offset = 4u; offset <= 5u; ++offset) {
        cl_uint fill = 0u;
        assert(clEnqueueFillImage(q, img, &fill, zero, all, 0u, NULL, NULL) == CL_SUCCESS);
        assert(clEnqueueWriteBuffer(q, sub, CL_TRUE, offset, sizeof(fresh), fresh, 0u, NULL, NULL) == CL_SUCCESS);
        assert(clEnqueueCopyBufferToImage(q, sub, img, offset, at, box, 0u, NULL, NULL) == CL_SUCCESS);
        assert(clEnqueueReadImage(q, img, CL_TRUE, at, box, 0u, 0u, got, 0u, NULL, NULL) == CL_SUCCESS);
        assert(memcmp(got, fresh, sizeof(fresh)) == 0);
        assert(clEnqueueReadImage(q, img, CL_TRUE, zero, all, 0u, 0u, got, 0u, NULL, NULL) == CL_SUCCESS);
        assert(got[0] == 0u && got[3] == 0u && got[5] == 91u);
    }

    /* mapping: read what is there, write back only the mapped box */
    size_t row = 0u, slice = 0u;
    assert(clEnqueueWriteImage(q, img, CL_TRUE, zero, all, 0u, 0u, texels, 0u, NULL, NULL) == CL_SUCCESS);
    assert(clEnqueueMapImage(q, img, CL_TRUE, CL_MAP_READ, at, box, &row, NULL, 0u, NULL, NULL, &err) == NULL);
    assert(err == CL_INVALID_VALUE); /* a 3D image needs somewhere to put the slice pitch */
    uint8_t *map = (uint8_t *)clEnqueueMapImage(q, img, CL_TRUE, CL_MAP_READ | CL_MAP_WRITE, at, box, &row, &slice, 0u,
                                                NULL, NULL, &err);
    assert(map != NULL && err == CL_SUCCESS && row >= 8u && slice >= 2u * row);
    cl_uint *last = (cl_uint *)(void *)(map + slice + row + 4u);
    assert(*(cl_uint *)(void *)map == 6u && *last == 23u);
    *last = 77u;
    assert(clEnqueueUnmapMemObject(q, img, map, 0u, NULL, NULL) == CL_SUCCESS);
    assert(clEnqueueReadImage(q, img, CL_TRUE, zero, all, 0u, 0u, got, 0u, NULL, NULL) == CL_SUCCESS);
    for (cl_uint i = 0u; i < 24u; ++i) assert(got[i] == (i == 22u ? 77u : i + 1u));

    /* an image over host memory maps to that memory, at its pitches */
    cl_uint host[2 * 8] = { 0u };
    cl_image_desc desc;
    memset(&desc, 0, sizeof(desc));
    desc.image_type = CL_MEM_OBJECT_IMAGE2D;
    desc.image_width = 4u;
    desc.image_height = 2u;
    desc.image_row_pitch = 32u;
    cl_mem over = clCreateImage(ctx, CL_MEM_READ_WRITE | CL_MEM_USE_HOST_PTR, &r32, &desc, host, &err);
    assert(over != NULL);
    const size_t plane[3] = { 4u, 2u, 1u }, corner[3] = { 1u, 1u, 0u }, one[3] = { 1u, 1u, 1u };
    const cl_uint nine = 9u;
    assert(clEnqueueFillImage(q, over, &nine, zero, plane, 0u, NULL, NULL) == CL_SUCCESS);
    slice = 1u;
    map = (uint8_t *)clEnqueueMapImage(q, over, CL_TRUE, CL_MAP_READ, corner, one, &row, &slice, 0u, NULL, NULL, &err);
    assert(map == (uint8_t *)&host[9] && row == 32u && slice == 0u && host[9] == 9u);
    assert(clEnqueueUnmapMemObject(q, over, map, 0u, NULL, NULL) == CL_SUCCESS);

    cl_mem objects[] = { img, buf, sub, over };
    assert(clEnqueueFillImage(q, buf, &nine, zero, plane, 0u, NULL, NULL) == CL_INVALID_MEM_OBJECT);
    assert(clEnqueueFillImage(q, img, NULL, zero, all, 0u, NULL, NULL) == CL_INVALID_VALUE);
    for (size_t i = 0u; i < 4u; ++i) assert(clReleaseMemObject(objects[i]) == CL_SUCCESS);
    assert(clReleaseCommandQueue(q) == CL_SUCCESS && clReleaseContext(ctx) == CL_SUCCESS);
    printf("[PASS] test_image_commands\n");
}

static void test_image_arrays(cl_device_id dev) {
    garnet_mock_last_view_type_fn view_type = (garnet_mock_last_view_type_fn)dlsym(
        dlopen(getenv("GARNET_OPENCL_VK_ICD"), RTLD_NOW), "garnet_mock_last_view_type");
    assert(view_type != NULL);
    cl_int err = 0;
    cl_context ctx = clCreateContext(NULL, 1u, &dev, NULL, NULL, &err);
    cl_command_queue q = clCreateCommandQueue(ctx, dev, 0u, &err);
    assert(ctx != NULL && q != NULL);
    const cl_image_format r8 = { CL_RGBA, CL_UNORM_INT8 };
    cl_uint in[4 * 2 * 3], out[4 * 2 * 3];
    for (cl_uint i = 0u; i < 24u; ++i) in[i] = 0x01020304u * (i + 1u);
    const size_t zero[3] = { 0u, 0u, 0u };

    /* 4x2, three layers: created from host memory, read back whole and one texel of layer 2 */
    cl_image_desc desc;
    memset(&desc, 0, sizeof(desc));
    desc.image_type = CL_MEM_OBJECT_IMAGE2D_ARRAY;
    desc.image_width = 4u;
    desc.image_height = 2u;
    desc.image_array_size = 3u;
    cl_mem layers = clCreateImage(ctx, CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR, &r8, &desc, in, &err);
    assert(layers != NULL && view_type() == 5 /* 2D array */);
    const size_t whole[3] = { 4u, 2u, 3u }, one[3] = { 1u, 1u, 1u }, corner[3] = { 3u, 1u, 2u };
    memset(out, 0, sizeof(out));
    assert(clEnqueueReadImage(q, layers, CL_TRUE, zero, whole, 0u, 0u, out, 0u, NULL, NULL) == CL_SUCCESS);
    assert(memcmp(in, out, sizeof(in)) == 0);
    assert(clEnqueueReadImage(q, layers, CL_TRUE, corner, one, 0u, 0u, out, 0u, NULL, NULL) == CL_SUCCESS);
    assert(out[0] == in[23]);
    const size_t past[3] = { 0u, 0u, 1u };
    assert(clEnqueueReadImage(q, layers, CL_TRUE, past, whole, 0u, 0u, out, 0u, NULL, NULL) == CL_INVALID_VALUE);

    /* layers copy to the slices of a 3D image and back */
    cl_image_desc deep = desc;
    deep.image_type = CL_MEM_OBJECT_IMAGE3D;
    deep.image_array_size = 0u;
    deep.image_depth = 3u;
    cl_mem volume = clCreateImage(ctx, CL_MEM_READ_WRITE, &r8, &deep, NULL, &err);
    cl_mem back = clCreateImage(ctx, CL_MEM_READ_WRITE, &r8, &desc, NULL, &err);
    assert(volume != NULL && back != NULL);
    assert(clEnqueueCopyImage(q, layers, volume, zero, zero, whole, 0u, NULL, NULL) == CL_SUCCESS);
    assert(clEnqueueCopyImage(q, volume, back, zero, zero, whole, 0u, NULL, NULL) == CL_SUCCESS);
    memset(out, 0, sizeof(out));
    assert(clEnqueueReadImage(q, back, CL_TRUE, zero, whole, 0u, 0u, out, 0u, NULL, NULL) == CL_SUCCESS);
    assert(memcmp(in, out, sizeof(in)) == 0);

    /* a 1D array counts its layers in the second coordinate, and the slice pitch separates them */
    memset(&desc, 0, sizeof(desc));
    desc.image_type = CL_MEM_OBJECT_IMAGE1D_ARRAY;
    desc.image_width = 4u;
    desc.image_array_size = 3u;
    desc.image_row_pitch = 16u;
    desc.image_slice_pitch = 32u; /* every second row of the input */
    cl_mem lines = clCreateImage(ctx, CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR, &r8, &desc, in, &err);
    assert(lines != NULL && view_type() == 4 /* 1D array */);
    const size_t all_lines[3] = { 4u, 3u, 1u }, second[3] = { 0u, 1u, 0u }, line[3] = { 4u, 1u, 1u };
    memset(out, 0, sizeof(out));
    assert(clEnqueueReadImage(q, lines, CL_TRUE, zero, all_lines, 0u, 0u, out, 0u, NULL, NULL) == CL_SUCCESS);
    for (size_t y = 0u; y < 3u; ++y) assert(memcmp(out + 4u * y, in + 8u * y, 16u) == 0);
    assert(clEnqueueWriteImage(q, lines, CL_TRUE, second, line, 0u, 0u, in, 0u, NULL, NULL) == CL_SUCCESS);
    assert(clEnqueueReadImage(q, lines, CL_TRUE, second, line, 0u, 0u, out, 0u, NULL, NULL) == CL_SUCCESS);
    assert(memcmp(out, in, 16u) == 0);
    assert(clEnqueueReadImage(q, lines, CL_TRUE, zero, whole, 0u, 0u, out, 0u, NULL, NULL) == CL_INVALID_VALUE);

    /* an array of one layer is still an array to the kernel */
    memset(&desc, 0, sizeof(desc));
    desc.image_type = CL_MEM_OBJECT_IMAGE2D_ARRAY;
    desc.image_width = 4u;
    desc.image_height = 2u;
    desc.image_array_size = 1u;
    cl_mem single = clCreateImage(ctx, CL_MEM_READ_WRITE, &r8, &desc, NULL, &err);
    assert(single != NULL && view_type() == 5);

    cl_mem all[] = { layers, volume, back, lines, single };
    for (size_t i = 0u; i < sizeof(all) / sizeof(all[0]); ++i) assert(clReleaseMemObject(all[i]) == CL_SUCCESS);
    assert(clReleaseCommandQueue(q) == CL_SUCCESS);
    assert(clReleaseContext(ctx) == CL_SUCCESS);
    printf("[PASS] test_image_arrays\n");
}

static void test_sampler_mask(cl_device_id dev) {
    garnet_mock_live_samplers_fn live =
        (garnet_mock_live_samplers_fn)dlsym(dlopen(getenv("GARNET_OPENCL_VK_ICD"), RTLD_NOW), "garnet_mock_live_samplers");
    assert(live != NULL);
    const int before = live();
    nd_fixture f = nd_open(dev, "reflect_sampler_mask");
    static const struct {
        cl_bool normalized;
        cl_addressing_mode address;
        cl_filter_mode filter;
        uint32_t mask;
        uint32_t bound; /* always with normalized coordinates */
    } cases[] = {
        { CL_FALSE, CL_ADDRESS_CLAMP_TO_EDGE, CL_FILTER_NEAREST, 0x12u, GARNET_MOCK_SAMPLER(0, 2, 0) },
        { CL_FALSE, CL_ADDRESS_CLAMP, CL_FILTER_LINEAR, 0x24u, GARNET_MOCK_SAMPLER(1, 3, 0) },
        { CL_FALSE, CL_ADDRESS_NONE, CL_FILTER_NEAREST, 0x10u, GARNET_MOCK_SAMPLER(0, 2, 0) },
        { CL_TRUE, CL_ADDRESS_REPEAT, CL_FILTER_LINEAR, 0x27u, GARNET_MOCK_SAMPLER(1, 0, 0) },
        { CL_TRUE, CL_ADDRESS_MIRRORED_REPEAT, CL_FILTER_NEAREST, 0x19u, GARNET_MOCK_SAMPLER(0, 1, 0) },
    };
    const size_t one = 1u;
    for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        cl_int err = 0;
        cl_sampler s = clCreateSampler(f.ctx, cases[i].normalized, cases[i].address, cases[i].filter, &err);
        assert(s != NULL);
        assert(clSetKernelArg(f.kern, 0u, sizeof(s), &s) == CL_SUCCESS);
        assert(nd_run(&f, 1u, NULL, &one, NULL) == CL_SUCCESS);
        const garnet_mock_dispatch *d = nd_one();
        uint32_t pushed = 0u;
        assert(d->push_size == 36u);
        memcpy(&pushed, d->push + 32u, sizeof(pushed));
        assert(pushed == cases[i].mask);
        assert(d->descriptor_count == 1u && find_descriptor(d, 0u, 1u)->sampler == cases[i].bound);
        assert(clReleaseSampler(s) == CL_SUCCESS);
    }
    nd_close(&f);
    assert(live() == before);

    char path[1024];
    snprintf(path, sizeof(path), "%s/reflect_sampler_mask.spv", g_fixture_dir);
    size_t len = 0u;
    uint8_t *spv = read_file_all(path, &len);
    const uint32_t outside = 256u;
    memcpy(constant_word(spv, len, 32u), &outside, 4u);
    expect_refused(dev, spv, len, "sampler mask");
    free(spv);
    printf("[PASS] test_sampler_mask\n");
}

static void test_literal_samplers(cl_device_id dev) {
    void *mock = dlopen(getenv("GARNET_OPENCL_VK_ICD"), RTLD_NOW);
    assert(mock != NULL);
    garnet_mock_live_samplers_fn live = (garnet_mock_live_samplers_fn)dlsym(mock, "garnet_mock_live_samplers");
    assert(live != NULL);
    const int before = live();

    nd_fixture f = nd_open(dev, "reflect_sampler");
    assert(live() == before + 4);
    cl_mem buf = clCreateBuffer(f.ctx, CL_MEM_READ_WRITE, 64u, NULL, NULL);
    assert(clSetKernelArg(f.kern, 0u, sizeof(buf), &buf) == CL_SUCCESS);
    const size_t one = 1u;
    assert(nd_run(&f, 1u, NULL, &one, NULL) == CL_SUCCESS);
    const garnet_mock_dispatch *d = nd_one();
    assert(d->descriptor_count == 5u);
    /* masks 37, 19, 20, 21 at bindings 0..3 */
    static const uint32_t expected[4] = {
        GARNET_MOCK_SAMPLER(1, 3 /* clamp to border */, 0),
        GARNET_MOCK_SAMPLER(0, 2 /* clamp to edge */, 0),
        GARNET_MOCK_SAMPLER(0, 3 /* clamp to border */, 1),
        GARNET_MOCK_SAMPLER(0, 3 /* clamp to border */, 0),
    };
    for (uint32_t b = 0u; b < 4u; ++b) {
        const garnet_mock_descriptor *s = find_descriptor(d, 0u, b);
        assert(s != NULL && s->type == 0u /* sampler */ && s->sampler == expected[b]);
    }
    assert(find_descriptor(d, 1u, 0u) != NULL);

    /* a kernel without arguments gets them too */
    cl_int err = 0;
    cl_kernel noargs = clCreateKernel(f.prog, "noargs", &err);
    assert(noargs != NULL);
    g_reset_dispatches();
    assert(clEnqueueNDRangeKernel(f.q, noargs, 1u, NULL, &one, NULL, 0u, NULL, NULL) == CL_SUCCESS);
    assert(nd_one()->descriptor_count == 4u);
    assert(clReleaseKernel(noargs) == CL_SUCCESS);
    assert(clReleaseMemObject(buf) == CL_SUCCESS);
    nd_close(&f);
    assert(live() == before);

    char path[1024];
    snprintf(path, sizeof(path), "%s/reflect_sampler.spv", g_fixture_dir);
    size_t len = 0u;
    uint8_t *spv = read_file_all(path, &len);
    static const uint32_t bad[] = {
        0x16u, /* unnormalized coordinates with repeat */
        0x18u, /* unnormalized coordinates with mirrored repeat */
        0x1Bu, /* no such addressing mode */
        0x05u, /* no filter mode */
        0x35u, /* two filter modes */
        0x55u, /* unknown bit */
    };
    uint8_t *mask = constant_word(spv, len, 37u);
    for (size_t i = 0u; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        memcpy(mask, &bad[i], 4u);
        expect_refused(dev, spv, len, "literal sampler");
    }
    free(spv);

    /* moved to set 1 the first sampler collides with the kernel's argument */
    spv = read_file_all(path, &len);
    const uint32_t set_one = 1u;
    memcpy(constant_word(spv, len, 0u), &set_one, 4u); /* the first zero constant is the samplers' set */
    expect_refused(dev, spv, len, "shares a binding");
    free(spv);
    printf("[PASS] test_literal_samplers\n");
}

/* size_t is 32 bits in kernels, so nothing may be larger than it can express. */
static void test_32bit_limits(cl_device_id dev) {
    nd_fixture f = nd_open(dev, "ndrange");
    cl_ulong max_alloc = 0u;
    assert(clGetDeviceInfo(dev, CL_DEVICE_MAX_MEM_ALLOC_SIZE, sizeof(max_alloc), &max_alloc, NULL) == CL_SUCCESS);
    assert(max_alloc == UINT32_MAX);
    cl_int err = CL_SUCCESS;
    assert(clCreateBuffer(f.ctx, CL_MEM_READ_WRITE, (size_t)UINT32_MAX + 1u, NULL, &err) == NULL);
    assert(err == CL_INVALID_BUFFER_SIZE);

    cl_mem buf = clCreateBuffer(f.ctx, CL_MEM_READ_WRITE, 64u, NULL, NULL);
    const uint32_t scalar = 1u;
    assert(clSetKernelArg(f.kern, 0u, sizeof(buf), &buf) == CL_SUCCESS);
    assert(clSetKernelArg(f.kern, 1u, sizeof(scalar), &scalar) == CL_SUCCESS);
    for (uint32_t d = 0u; d < 3u; ++d) {
        size_t gws[3] = { 4u, 4u, 4u };
        gws[d] = (size_t)UINT32_MAX + 1u;
        assert(nd_run(&f, 3u, NULL, gws, NULL) == CL_INVALID_GLOBAL_WORK_SIZE);
        /* offset plus size has to be representable as well */
        size_t off[3] = { 0u, 0u, 0u };
        gws[d] = 4u;
        off[d] = UINT32_MAX - 3u;
        assert(nd_run(&f, 3u, off, gws, NULL) == CL_INVALID_GLOBAL_OFFSET);
        assert(nd_dispatch_count() == 0u);
        off[d] = UINT32_MAX - 4u;
        assert(nd_run(&f, 3u, off, gws, NULL) == CL_SUCCESS);
    }
    assert(clReleaseMemObject(buf) == CL_SUCCESS);
    nd_close(&f);
    printf("[PASS] test_32bit_limits\n");
}

static void test_device_features(cl_device_id dev) {
    void *mock = dlopen(getenv("GARNET_OPENCL_VK_ICD"), RTLD_NOW);
    assert(mock != NULL);
    garnet_mock_enabled_features_fn enabled =
        (garnet_mock_enabled_features_fn)dlsym(mock, "garnet_mock_enabled_features");
    assert(enabled != NULL);
    const uint32_t wanted = GARNET_MOCK_FEATURE_INT8 | GARNET_MOCK_FEATURE_INT16 | GARNET_MOCK_FEATURE_STORAGE8 |
                            GARNET_MOCK_FEATURE_STORAGE16 | GARNET_MOCK_FEATURE_VARIABLE_POINTERS |
                            GARNET_MOCK_FEATURE_MEMORY_MODEL | GARNET_MOCK_FEATURE_IMAGE_WITHOUT_FORMAT;
    assert(enabled() == wanted);

    /* size_t is 32 bits in what clspv produces by default, which is how sources are compiled here */
    cl_uint bits = 0u;
    assert(clGetDeviceInfo(dev, CL_DEVICE_ADDRESS_BITS, sizeof(bits), &bits, NULL) == CL_SUCCESS);
    assert(bits == 32u);

    nd_fixture f = nd_open(dev, "caps"); /* builds */
    nd_close(&f);

    char path[1024];
    snprintf(path, sizeof(path), "%s/caps_missing.spv", g_fixture_dir);
    size_t len = 0u;
    uint8_t *spv = read_file_all(path, &len);
    cl_int err = 0;
    cl_context ctx = clCreateContext(NULL, 1u, &dev, NULL, NULL, &err);
    cl_program prog = clCreateProgramWithIL(ctx, spv, len, &err);
    assert(prog != NULL && err == CL_SUCCESS);
    free(spv);
    assert(clBuildProgram(prog, 1u, &dev, "", NULL, NULL) == CL_BUILD_PROGRAM_FAILURE);
    char log[512] = "";
    assert(clGetProgramBuildInfo(prog, dev, CL_PROGRAM_BUILD_LOG, sizeof(log), log, NULL) == CL_SUCCESS);
    assert(strstr(log, "StoragePushConstant8") != NULL);
    assert(clCreateKernel(prog, "caps_missing", &err) == NULL && err == CL_INVALID_PROGRAM_EXECUTABLE);
    assert(clReleaseProgram(prog) == CL_SUCCESS);
    assert(clReleaseContext(ctx) == CL_SUCCESS);
    printf("[PASS] test_device_features\n");
}

/* Cached memory without HOST_COHERENT must not be treated as host_cached. */
static void test_noncoherent_cached_child(void) {
    cl_platform_id plat = NULL;
    cl_device_id dev = NULL;
    assert(clIcdGetPlatformIDsKHR(1u, &plat, NULL) == CL_SUCCESS && plat != NULL);
    assert(clGetDeviceIDs(plat, CL_DEVICE_TYPE_GPU, 1u, &dev, NULL) == CL_SUCCESS && dev != NULL);
    garnet_mock_buffer_copies_fn copies = (garnet_mock_buffer_copies_fn)dlsym(
        dlopen(getenv("GARNET_OPENCL_VK_ICD"), RTLD_NOW), "garnet_mock_buffer_copies");
    assert(copies != NULL);
    cl_int err = 0;
    cl_context ctx = clCreateContext(NULL, 1u, &dev, NULL, NULL, &err);
    assert(ctx != NULL && err == CL_SUCCESS);
    cl_command_queue q = clCreateCommandQueue(ctx, dev, 0u, &err);
    assert(q != NULL && err == CL_SUCCESS);
    enum { N = 65536 };
    uint8_t *in = (uint8_t *)malloc(N), *out = (uint8_t *)calloc(1u, N);
    assert(in && out);
    for (int i = 0; i < N; ++i) in[i] = (uint8_t)(i * 11);
    cl_mem buf = clCreateBuffer(ctx, CL_MEM_COPY_HOST_PTR, N, in, &err);
    assert(buf != NULL && err == CL_SUCCESS);
    const uint32_t before = copies();
    assert(clEnqueueReadBuffer(q, buf, CL_TRUE, 0u, N, out, 0u, NULL, NULL) == CL_SUCCESS);
    assert(copies() == before && memcmp(out, in, N) == 0);
    free(in);
    free(out);
    assert(clReleaseMemObject(buf) == CL_SUCCESS);
    assert(clReleaseCommandQueue(q) == CL_SUCCESS);
    assert(clReleaseContext(ctx) == CL_SUCCESS);
    printf("[PASS] test_noncoherent_cached_fallback\n");
}

/* Large reads go through cached memory; the CPU is slow at reading the BAR. */
static void test_staged_read(cl_device_id dev, const char *self_path) {
    garnet_mock_buffer_copies_fn copies = (garnet_mock_buffer_copies_fn)dlsym(
        dlopen(getenv("GARNET_OPENCL_VK_ICD"), RTLD_NOW), "garnet_mock_buffer_copies");
    assert(copies);
    cl_int err = 0;
    cl_context ctx = clCreateContext(NULL, 1u, &dev, NULL, NULL, &err);
    cl_command_queue q = clCreateCommandQueue(ctx, dev, 0u, &err);
    enum { N = 65536 };
    uint8_t *in = (uint8_t *)malloc(N), *out = (uint8_t *)calloc(1u, N);
    for (int i = 0; i < N; ++i) in[i] = (uint8_t)(i * 7);
    cl_mem buf = clCreateBuffer(ctx, CL_MEM_COPY_HOST_PTR, N, in, &err);
    uint32_t before = copies();
    assert(clEnqueueReadBuffer(q, buf, CL_TRUE, 16u, N - 16u, out, 0u, NULL, NULL) == CL_SUCCESS);
    assert(copies() == before + 1u && memcmp(out, in + 16, N - 16u) == 0);
    before = copies();
    assert(clEnqueueReadBuffer(q, buf, CL_TRUE, 0u, 4096u, out, 0u, NULL, NULL) == CL_SUCCESS);
    setenv("GARNET_CL_STAGED_READ", "0", 1);
    assert(clEnqueueReadBuffer(q, buf, CL_TRUE, 0u, N, out, 0u, NULL, NULL) == CL_SUCCESS);
    unsetenv("GARNET_CL_STAGED_READ");
    assert(copies() == before && memcmp(out, in, N) == 0);
    free(in);
    free(out);
    clReleaseMemObject(buf);
    clReleaseCommandQueue(q);
    clReleaseContext(ctx);
    printf("[PASS] test_staged_read\n");

    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        setenv("GARNET_MOCK_VK_NONCOHERENT_CACHED", "1", 1);
        execl(self_path, self_path, "--test-noncoherent-cached", (char *)NULL);
        _exit(127);
    }
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "--test-noncoherent-cached") == 0) {
        test_noncoherent_cached_child();
        return 0;
    }
    if (argc < 4) {
        fprintf(stderr, "Usage: %s <vec_add_scale.spv> <mock_clspv.sh> <fixture-dir>\n", argv[0]);
        return 2;
    }

    size_t spv_len = 0u;
    uint8_t *spv_bytes = read_file_all(argv[1], &spv_len);

    cl_platform_id plat = NULL;
    cl_device_id dev = NULL;
    test_platform_and_device(&plat, &dev);
    test_context_queue_events(plat, dev);
    test_memory_objects(plat, dev);
    test_spv_reflection_and_fuzz(spv_bytes, spv_len);
    test_end_to_end_dispatch(plat, dev, spv_bytes, spv_len);
    test_source_compiler_hook(plat, dev, argv[2]);
    test_failed_rebuild(dev, argv[2]);
    test_program_create_on_small_stack(dev, spv_bytes, spv_len, argv[2]);
    g_fixture_dir = argv[3];
    load_mock_log();
    test_work_group_size(dev, spv_bytes, spv_len);
    test_local_pointer_args(dev);
    test_empty_ndrange(dev);
    test_null_buffer_arg(dev);
    test_global_offset(dev);
    test_split_dispatch(dev);
    test_reflected_arguments(dev);
    test_device_features(dev);
    test_literal_samplers(dev);
    test_sampler_mask(dev);
    test_image_arrays(dev);
    test_image_commands(dev);
    test_dispatch_table(plat, dev);
    test_32bit_limits(dev);
    test_staged_read(dev, argv[0]);

    free(spv_bytes);
    printf("ALL OPENCL 3.0 ICD TESTS PASSED\n");
    return 0;
}
