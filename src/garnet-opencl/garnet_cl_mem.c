#include "garnet_cl_internal.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

static bool range_overflow(size_t offset, size_t size, size_t limit) {
    return offset > limit || size > limit - offset;
}

static cl_int validate_mem_flags(cl_mem_flags flags, void *host_ptr, bool is_sub_buffer) {
    const cl_mem_flags known = CL_MEM_READ_WRITE | CL_MEM_WRITE_ONLY | CL_MEM_READ_ONLY | CL_MEM_USE_HOST_PTR |
                               CL_MEM_ALLOC_HOST_PTR | CL_MEM_COPY_HOST_PTR | CL_MEM_HOST_WRITE_ONLY |
                               CL_MEM_HOST_READ_ONLY | CL_MEM_HOST_NO_ACCESS | CL_MEM_KERNEL_READ_AND_WRITE;
    if ((flags & ~known) != 0u) return CL_INVALID_VALUE;

    const cl_mem_flags rw = flags & (CL_MEM_READ_WRITE | CL_MEM_WRITE_ONLY | CL_MEM_READ_ONLY);
    if (rw != 0u && rw != CL_MEM_READ_WRITE && rw != CL_MEM_WRITE_ONLY && rw != CL_MEM_READ_ONLY) {
        return CL_INVALID_VALUE;
    }

    const cl_mem_flags host_access = flags & (CL_MEM_HOST_WRITE_ONLY | CL_MEM_HOST_READ_ONLY | CL_MEM_HOST_NO_ACCESS);
    if (host_access != 0u && host_access != CL_MEM_HOST_WRITE_ONLY && host_access != CL_MEM_HOST_READ_ONLY &&
        host_access != CL_MEM_HOST_NO_ACCESS) {
        return CL_INVALID_VALUE;
    }

    if (is_sub_buffer) {
        if ((flags & (CL_MEM_USE_HOST_PTR | CL_MEM_ALLOC_HOST_PTR | CL_MEM_COPY_HOST_PTR)) != 0u) {
            return CL_INVALID_VALUE;
        }
        return CL_SUCCESS;
    }

    if ((flags & CL_MEM_USE_HOST_PTR) != 0u && (flags & (CL_MEM_ALLOC_HOST_PTR | CL_MEM_COPY_HOST_PTR)) != 0u) {
        return CL_INVALID_VALUE;
    }

    const bool needs_host = (flags & (CL_MEM_USE_HOST_PTR | CL_MEM_COPY_HOST_PTR)) != 0u;
    if (needs_host && !host_ptr) return CL_INVALID_HOST_PTR;
    if (!needs_host && host_ptr) return CL_INVALID_HOST_PTR;
    return CL_SUCCESS;
}

static garnet_vk_buffer *mem_backing_vk_buf(cl_mem m, size_t *base_offset_out) {
    if (m->parent) {
        *base_offset_out = m->offset;
        return &m->parent->vk_buf;
    }
    *base_offset_out = 0u;
    return &m->vk_buf;
}

cl_mem clCreateBufferWithProperties(cl_context context, const cl_mem_properties *properties, cl_mem_flags flags,
                                    size_t size, void *host_ptr, cl_int *errcode_ret) {
    if (!garnet_cl_valid_context(context)) {
        if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT;
        return NULL;
    }
    if (properties && properties[0] != 0u) {
        if (errcode_ret) *errcode_ret = CL_INVALID_PROPERTY;
        return NULL;
    }
    const cl_int ferr = validate_mem_flags(flags, host_ptr, false);
    if (ferr != CL_SUCCESS) {
        if (errcode_ret) *errcode_ret = ferr;
        return NULL;
    }

    garnet_vk_device *vk = garnet_cl_context_primary_vk(context);
    if (!vk) {
        if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT;
        return NULL;
    }
    if (size == 0u || (uint64_t)size > vk->max_mem_alloc_size) {
        if (errcode_ret) *errcode_ret = CL_INVALID_BUFFER_SIZE;
        return NULL;
    }

    if ((flags & (CL_MEM_READ_WRITE | CL_MEM_WRITE_ONLY | CL_MEM_READ_ONLY)) == 0u) {
        flags |= CL_MEM_READ_WRITE;
    }

    struct _cl_mem *m = (struct _cl_mem *)calloc(1u, sizeof(*m));
    if (!m) {
        if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY;
        return NULL;
    }

    const bool want_host_visible = (flags & (CL_MEM_ALLOC_HOST_PTR | CL_MEM_USE_HOST_PTR)) != 0u;
    if (!garnet_vk_buffer_create(vk, (uint64_t)size, want_host_visible, &m->vk_buf)) {
        free(m);
        if (errcode_ret) *errcode_ret = CL_MEM_OBJECT_ALLOCATION_FAILURE;
        return NULL;
    }

    if ((flags & (CL_MEM_COPY_HOST_PTR | CL_MEM_USE_HOST_PTR)) != 0u) {
        if (!garnet_vk_buffer_write(vk, &m->vk_buf, 0u, (uint64_t)size, host_ptr, false, NULL)) {
            garnet_vk_buffer_destroy(vk, &m->vk_buf);
            free(m);
            if (errcode_ret) *errcode_ret = CL_MEM_OBJECT_ALLOCATION_FAILURE;
            return NULL;
        }
    }

    m->dispatch = &garnet_cl_icd_dispatch_table;
    m->magic = GARNET_MAGIC_MEM;
    atomic_init(&m->refcount, 1u);
    pthread_mutex_init(&m->lock, NULL);
    m->context = context;
    m->type = CL_MEM_OBJECT_BUFFER;
    m->flags = flags;
    m->size = size;
    m->host_ptr = (flags & CL_MEM_USE_HOST_PTR) != 0u ? host_ptr : NULL;
    if (properties) {
        m->properties = (cl_mem_properties *)calloc(1u, sizeof(cl_mem_properties));
        if (m->properties) m->property_count = 1u;
    }
    clRetainContext(context);

    if (errcode_ret) *errcode_ret = CL_SUCCESS;
    return m;
}

cl_mem clCreateBuffer(cl_context context, cl_mem_flags flags, size_t size, void *host_ptr, cl_int *errcode_ret) {
    return clCreateBufferWithProperties(context, NULL, flags, size, host_ptr, errcode_ret);
}

cl_mem clCreateSubBuffer(cl_mem buffer, cl_mem_flags flags, cl_buffer_create_type buffer_create_type,
                         const void *buffer_create_info, cl_int *errcode_ret) {
    if (!garnet_cl_valid_mem(buffer) || buffer->is_image || buffer->parent != NULL) {
        if (errcode_ret) *errcode_ret = CL_INVALID_MEM_OBJECT;
        return NULL;
    }
    if (buffer_create_type != CL_BUFFER_CREATE_TYPE_REGION || !buffer_create_info) {
        if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
        return NULL;
    }

    const cl_int ferr = validate_mem_flags(flags, NULL, true);
    if (ferr != CL_SUCCESS) {
        if (errcode_ret) *errcode_ret = ferr;
        return NULL;
    }

    /* Enforce parent/sub-buffer access flag compatibility */
    if ((buffer->flags & CL_MEM_WRITE_ONLY) != 0u && (flags & (CL_MEM_READ_WRITE | CL_MEM_READ_ONLY)) != 0u) {
        if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
        return NULL;
    }
    if ((buffer->flags & CL_MEM_READ_ONLY) != 0u && (flags & (CL_MEM_READ_WRITE | CL_MEM_WRITE_ONLY)) != 0u) {
        if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
        return NULL;
    }
    if ((buffer->flags & CL_MEM_HOST_NO_ACCESS) != 0u &&
        (flags & (CL_MEM_HOST_READ_ONLY | CL_MEM_HOST_WRITE_ONLY)) != 0u) {
        if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
        return NULL;
    }
    if ((buffer->flags & CL_MEM_HOST_WRITE_ONLY) != 0u && (flags & CL_MEM_HOST_READ_ONLY) != 0u) {
        if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
        return NULL;
    }
    if ((buffer->flags & CL_MEM_HOST_READ_ONLY) != 0u && (flags & CL_MEM_HOST_WRITE_ONLY) != 0u) {
        if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
        return NULL;
    }

    const cl_buffer_region *region = (const cl_buffer_region *)buffer_create_info;
    if (region->size == 0u) {
        if (errcode_ret) *errcode_ret = CL_INVALID_BUFFER_SIZE;
        return NULL;
    }
    if (range_overflow(region->origin, region->size, buffer->size)) {
        if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
        return NULL;
    }

    garnet_vk_device *vk = garnet_cl_context_primary_vk(buffer->context);
    const size_t align_bytes = (vk && vk->mem_base_addr_align_bits >= 8u) ? (vk->mem_base_addr_align_bits / 8u) : 128u;
    if ((region->origin % align_bytes) != 0u) {
        if (errcode_ret) *errcode_ret = CL_MISALIGNED_SUB_BUFFER_OFFSET;
        return NULL;
    }

    cl_mem_flags eff_flags = flags;
    if ((eff_flags & (CL_MEM_READ_WRITE | CL_MEM_WRITE_ONLY | CL_MEM_READ_ONLY)) == 0u) {
        eff_flags |= (buffer->flags & (CL_MEM_READ_WRITE | CL_MEM_WRITE_ONLY | CL_MEM_READ_ONLY));
    }
    if ((eff_flags & (CL_MEM_HOST_WRITE_ONLY | CL_MEM_HOST_READ_ONLY | CL_MEM_HOST_NO_ACCESS)) == 0u) {
        eff_flags |= (buffer->flags & (CL_MEM_HOST_WRITE_ONLY | CL_MEM_HOST_READ_ONLY | CL_MEM_HOST_NO_ACCESS));
    }
    eff_flags |= (buffer->flags & (CL_MEM_USE_HOST_PTR | CL_MEM_ALLOC_HOST_PTR | CL_MEM_COPY_HOST_PTR));

    struct _cl_mem *sub = (struct _cl_mem *)calloc(1u, sizeof(*sub));
    if (!sub) {
        if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY;
        return NULL;
    }
    sub->dispatch = &garnet_cl_icd_dispatch_table;
    sub->magic = GARNET_MAGIC_MEM;
    atomic_init(&sub->refcount, 1u);
    pthread_mutex_init(&sub->lock, NULL);
    sub->context = buffer->context;
    sub->type = CL_MEM_OBJECT_BUFFER;
    sub->flags = eff_flags;
    sub->size = region->size;
    sub->offset = region->origin;
    sub->parent = buffer;
    sub->host_ptr = buffer->host_ptr ? ((uint8_t *)buffer->host_ptr + region->origin) : NULL;
    clRetainContext(buffer->context);
    clRetainMemObject(buffer);

    if (errcode_ret) *errcode_ret = CL_SUCCESS;
    return sub;
}

typedef struct cl_vk_format_entry {
    cl_channel_order order;
    cl_channel_type type;
    VkFormat vk_format;
    uint32_t elem_size;
} cl_vk_format_entry;

static const cl_vk_format_entry g_supported_formats[] = {
    { CL_R, CL_UNORM_INT8, VK_FORMAT_R8_UNORM, 1u },
    { CL_R, CL_UNSIGNED_INT8, VK_FORMAT_R8_UINT, 1u },
    { CL_R, CL_SIGNED_INT8, VK_FORMAT_R8_SINT, 1u },
    { CL_R, CL_HALF_FLOAT, VK_FORMAT_R16_SFLOAT, 2u },
    { CL_R, CL_FLOAT, VK_FORMAT_R32_SFLOAT, 4u },
    { CL_R, CL_UNSIGNED_INT32, VK_FORMAT_R32_UINT, 4u },
    { CL_R, CL_SIGNED_INT32, VK_FORMAT_R32_SINT, 4u },
    { CL_RG, CL_UNORM_INT8, VK_FORMAT_R8G8_UNORM, 2u },
    { CL_RG, CL_HALF_FLOAT, VK_FORMAT_R16G16_SFLOAT, 4u },
    { CL_RG, CL_FLOAT, VK_FORMAT_R32G32_SFLOAT, 8u },
    { CL_RGBA, CL_UNORM_INT8, VK_FORMAT_R8G8B8A8_UNORM, 4u },
    { CL_RGBA, CL_UNSIGNED_INT8, VK_FORMAT_R8G8B8A8_UINT, 4u },
    { CL_RGBA, CL_SIGNED_INT8, VK_FORMAT_R8G8B8A8_SINT, 4u },
    { CL_RGBA, CL_HALF_FLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, 8u },
    { CL_RGBA, CL_FLOAT, VK_FORMAT_R32G32B32A32_SFLOAT, 16u },
    { CL_RGBA, CL_UNSIGNED_INT32, VK_FORMAT_R32G32B32A32_UINT, 16u },
    { CL_RGBA, CL_SIGNED_INT32, VK_FORMAT_R32G32B32A32_SINT, 16u },
    { CL_BGRA, CL_UNORM_INT8, VK_FORMAT_B8G8R8A8_UNORM, 4u },
};

static const cl_vk_format_entry *find_image_format(const cl_image_format *fmt) {
    if (!fmt) return NULL;
    for (size_t i = 0u; i < sizeof(g_supported_formats) / sizeof(g_supported_formats[0]); ++i) {
        if (g_supported_formats[i].order == fmt->image_channel_order &&
            g_supported_formats[i].type == fmt->image_channel_data_type) {
            return &g_supported_formats[i];
        }
    }
    return NULL;
}

cl_int clGetSupportedImageFormats(cl_context context, cl_mem_flags flags, cl_mem_object_type image_type,
                                  cl_uint num_entries, cl_image_format *image_formats, cl_uint *num_image_formats) {
    if (!garnet_cl_valid_context(context)) return CL_INVALID_CONTEXT;
    if ((image_formats && num_entries == 0u) || (!image_formats && !num_image_formats)) return CL_INVALID_VALUE;
    (void)flags;
    if (image_type != CL_MEM_OBJECT_IMAGE1D && image_type != CL_MEM_OBJECT_IMAGE1D_ARRAY &&
        image_type != CL_MEM_OBJECT_IMAGE2D && image_type != CL_MEM_OBJECT_IMAGE2D_ARRAY &&
        image_type != CL_MEM_OBJECT_IMAGE3D) {
        return CL_INVALID_VALUE;
    }

    const cl_uint count = (cl_uint)(sizeof(g_supported_formats) / sizeof(g_supported_formats[0]));
    if (num_image_formats) *num_image_formats = count;
    if (image_formats) {
        const cl_uint n = num_entries < count ? num_entries : count;
        for (cl_uint i = 0u; i < n; ++i) {
            image_formats[i].image_channel_order = g_supported_formats[i].order;
            image_formats[i].image_channel_data_type = g_supported_formats[i].type;
        }
    }
    return CL_SUCCESS;
}

cl_mem clCreateImageWithProperties(cl_context context, const cl_mem_properties *properties, cl_mem_flags flags,
                                   const cl_image_format *image_format, const cl_image_desc *image_desc, void *host_ptr,
                                   cl_int *errcode_ret) {
    if (!garnet_cl_valid_context(context)) {
        if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT;
        return NULL;
    }
    if (properties && properties[0] != 0u) {
        if (errcode_ret) *errcode_ret = CL_INVALID_PROPERTY;
        return NULL;
    }
    if (!image_format) {
        if (errcode_ret) *errcode_ret = CL_INVALID_IMAGE_FORMAT_DESCRIPTOR;
        return NULL;
    }
    if (!image_desc) {
        if (errcode_ret) *errcode_ret = CL_INVALID_IMAGE_DESCRIPTOR;
        return NULL;
    }
    const cl_int ferr = validate_mem_flags(flags, host_ptr, false);
    if (ferr != CL_SUCCESS) {
        if (errcode_ret) *errcode_ret = ferr;
        return NULL;
    }

    const cl_vk_format_entry *fe = find_image_format(image_format);
    if (!fe) {
        if (errcode_ret) *errcode_ret = CL_IMAGE_FORMAT_NOT_SUPPORTED;
        return NULL;
    }

    garnet_vk_device *vk = garnet_cl_context_primary_vk(context);
    if (!vk) {
        if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT;
        return NULL;
    }

    VkImageType vk_type = VK_IMAGE_TYPE_2D;
    uint32_t w = (uint32_t)image_desc->image_width;
    uint32_t h = 1u;
    uint32_t d = 1u;
    uint32_t layers = 1u;
    switch (image_desc->image_type) {
        case CL_MEM_OBJECT_IMAGE1D:
            vk_type = VK_IMAGE_TYPE_1D;
            if (w == 0u || w > vk->max_image2d_dim) {
                if (errcode_ret) *errcode_ret = CL_INVALID_IMAGE_SIZE;
                return NULL;
            }
            break;
        case CL_MEM_OBJECT_IMAGE1D_ARRAY:
            vk_type = VK_IMAGE_TYPE_1D;
            layers = (uint32_t)image_desc->image_array_size;
            if (w == 0u || w > vk->max_image2d_dim || layers == 0u || layers > vk->max_image_array_layers) {
                if (errcode_ret) *errcode_ret = CL_INVALID_IMAGE_SIZE;
                return NULL;
            }
            break;
        case CL_MEM_OBJECT_IMAGE2D:
            vk_type = VK_IMAGE_TYPE_2D;
            h = (uint32_t)image_desc->image_height;
            if (w == 0u || h == 0u || w > vk->max_image2d_dim || h > vk->max_image2d_dim) {
                if (errcode_ret) *errcode_ret = CL_INVALID_IMAGE_SIZE;
                return NULL;
            }
            break;
        case CL_MEM_OBJECT_IMAGE2D_ARRAY:
            vk_type = VK_IMAGE_TYPE_2D;
            h = (uint32_t)image_desc->image_height;
            layers = (uint32_t)image_desc->image_array_size;
            if (w == 0u || h == 0u || w > vk->max_image2d_dim || h > vk->max_image2d_dim || layers == 0u ||
                layers > vk->max_image_array_layers) {
                if (errcode_ret) *errcode_ret = CL_INVALID_IMAGE_SIZE;
                return NULL;
            }
            break;
        case CL_MEM_OBJECT_IMAGE3D:
            vk_type = VK_IMAGE_TYPE_3D;
            h = (uint32_t)image_desc->image_height;
            d = (uint32_t)image_desc->image_depth;
            if (w == 0u || h == 0u || d < 2u || w > vk->max_image3d_dim || h > vk->max_image3d_dim ||
                d > vk->max_image3d_dim) {
                if (errcode_ret) *errcode_ret = CL_INVALID_IMAGE_SIZE;
                return NULL;
            }
            break;
        default:
            if (errcode_ret) *errcode_ret = CL_INVALID_IMAGE_DESCRIPTOR;
            return NULL;
    }

    if ((flags & (CL_MEM_READ_WRITE | CL_MEM_WRITE_ONLY | CL_MEM_READ_ONLY)) == 0u) {
        flags |= CL_MEM_READ_WRITE;
    }

    struct _cl_mem *img = (struct _cl_mem *)calloc(1u, sizeof(*img));
    if (!img) {
        if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY;
        return NULL;
    }

    const bool is_array =
        image_desc->image_type == CL_MEM_OBJECT_IMAGE1D_ARRAY || image_desc->image_type == CL_MEM_OBJECT_IMAGE2D_ARRAY;
    if (!garnet_vk_image_create(vk, vk_type, fe->vk_format, w, h, d, layers, is_array, fe->elem_size, &img->vk_img)) {
        free(img);
        if (errcode_ret) *errcode_ret = CL_MEM_OBJECT_ALLOCATION_FAILURE;
        return NULL;
    }

    const size_t row_pitch = image_desc->image_row_pitch ? image_desc->image_row_pitch : ((size_t)w * fe->elem_size);
    const size_t slice_pitch = image_desc->image_slice_pitch ? image_desc->image_slice_pitch : (row_pitch * h);

    if ((flags & (CL_MEM_COPY_HOST_PTR | CL_MEM_USE_HOST_PTR)) != 0u) {
        const size_t origin[3] = { 0u, 0u, 0u };
        const size_t region[3] = { w, h, is_array ? layers : d };
        if (!garnet_vk_image_transfer(vk, &img->vk_img, origin, region, row_pitch, slice_pitch, host_ptr, true, false,
                                      NULL)) {
            garnet_vk_image_destroy(vk, &img->vk_img);
            free(img);
            if (errcode_ret) *errcode_ret = CL_MEM_OBJECT_ALLOCATION_FAILURE;
            return NULL;
        }
    }

    img->dispatch = &garnet_cl_icd_dispatch_table;
    img->magic = GARNET_MAGIC_MEM;
    atomic_init(&img->refcount, 1u);
    pthread_mutex_init(&img->lock, NULL);
    img->context = context;
    img->type = image_desc->image_type;
    img->flags = flags;
    img->is_image = true;
    img->img_format = *image_format;
    img->img_desc = *image_desc;
    img->img_elem_size = fe->elem_size;
    img->img_row_pitch = row_pitch;
    img->img_slice_pitch = slice_pitch;
    img->size = (size_t)w * (size_t)h * (size_t)d * (size_t)layers * fe->elem_size;
    img->host_ptr = (flags & CL_MEM_USE_HOST_PTR) != 0u ? host_ptr : NULL;
    clRetainContext(context);

    if (errcode_ret) *errcode_ret = CL_SUCCESS;
    return img;
}

cl_mem clCreateImage(cl_context context, cl_mem_flags flags, const cl_image_format *image_format,
                     const cl_image_desc *image_desc, void *host_ptr, cl_int *errcode_ret) {
    return clCreateImageWithProperties(context, NULL, flags, image_format, image_desc, host_ptr, errcode_ret);
}

cl_int clRetainMemObject(cl_mem memobj) {
    if (!garnet_cl_valid_mem(memobj)) return CL_INVALID_MEM_OBJECT;
    atomic_fetch_add_explicit(&memobj->refcount, 1u, memory_order_relaxed);
    return CL_SUCCESS;
}

cl_int clReleaseMemObject(cl_mem memobj) {
    if (!garnet_cl_valid_mem(memobj)) return CL_INVALID_MEM_OBJECT;
    if (atomic_fetch_sub_explicit(&memobj->refcount, 1u, memory_order_acq_rel) == 1u) {
        for (int i = (int)memobj->dtor_cb_count - 1; i >= 0; --i) {
            if (memobj->dtor_cbs[i].fn) memobj->dtor_cbs[i].fn(memobj, memobj->dtor_cbs[i].user_data);
        }
        for (uint32_t i = 0u; i < GARNET_CL_MAX_ACTIVE_MAPS; ++i) {
            if (memobj->mappings[i].active && memobj->mappings[i].owns_alloc) {
                free(memobj->mappings[i].host_ptr);
            }
        }
        cl_context ctx = memobj->context;
        cl_mem parent = memobj->parent;
        garnet_vk_device *vk = garnet_cl_context_primary_vk(ctx);
        if (!parent && vk) {
            if (memobj->is_image) {
                garnet_vk_image_destroy(vk, &memobj->vk_img);
            } else {
                garnet_vk_buffer_destroy(vk, &memobj->vk_buf);
            }
        }
        pthread_mutex_destroy(&memobj->lock);
        free(memobj->properties);
        memobj->magic = 0u;
        free(memobj);
        if (parent) clReleaseMemObject(parent);
        clReleaseContext(ctx);
    }
    return CL_SUCCESS;
}

cl_int clSetMemObjectDestructorCallback(cl_mem memobj, void (*pfn_notify)(cl_mem, void *), void *user_data) {
    if (!garnet_cl_valid_mem(memobj)) return CL_INVALID_MEM_OBJECT;
    if (!pfn_notify) return CL_INVALID_VALUE;
    pthread_mutex_lock(&memobj->lock);
    if (memobj->dtor_cb_count >= GARNET_CL_MAX_DTOR_CBS) {
        pthread_mutex_unlock(&memobj->lock);
        return CL_OUT_OF_HOST_MEMORY;
    }
    memobj->dtor_cbs[memobj->dtor_cb_count].fn = pfn_notify;
    memobj->dtor_cbs[memobj->dtor_cb_count].user_data = user_data;
    memobj->dtor_cb_count++;
    pthread_mutex_unlock(&memobj->lock);
    return CL_SUCCESS;
}

cl_int clGetMemObjectInfo(cl_mem memobj, cl_mem_info param_name, size_t param_value_size, void *param_value,
                          size_t *param_value_size_ret) {
    if (!garnet_cl_valid_mem(memobj)) return CL_INVALID_MEM_OBJECT;
    switch (param_name) {
        case CL_MEM_TYPE:
            return garnet_cl_copy_info(&memobj->type, sizeof(memobj->type), param_value_size, param_value,
                                       param_value_size_ret);
        case CL_MEM_FLAGS:
            return garnet_cl_copy_info(&memobj->flags, sizeof(memobj->flags), param_value_size, param_value,
                                       param_value_size_ret);
        case CL_MEM_SIZE:
            return garnet_cl_copy_info(&memobj->size, sizeof(memobj->size), param_value_size, param_value,
                                       param_value_size_ret);
        case CL_MEM_HOST_PTR:
            return garnet_cl_copy_info(&memobj->host_ptr, sizeof(memobj->host_ptr), param_value_size, param_value,
                                       param_value_size_ret);
        case CL_MEM_MAP_COUNT: {
            pthread_mutex_lock(&memobj->lock);
            const cl_uint mc = memobj->map_count;
            pthread_mutex_unlock(&memobj->lock);
            return garnet_cl_copy_info(&mc, sizeof(mc), param_value_size, param_value, param_value_size_ret);
        }
        case CL_MEM_REFERENCE_COUNT: {
            const cl_uint rc = atomic_load_explicit(&memobj->refcount, memory_order_relaxed);
            return garnet_cl_copy_info(&rc, sizeof(rc), param_value_size, param_value, param_value_size_ret);
        }
        case CL_MEM_CONTEXT:
            return garnet_cl_copy_info(&memobj->context, sizeof(memobj->context), param_value_size, param_value,
                                       param_value_size_ret);
        case CL_MEM_ASSOCIATED_MEMOBJECT:
            return garnet_cl_copy_info(&memobj->parent, sizeof(memobj->parent), param_value_size, param_value,
                                       param_value_size_ret);
        case CL_MEM_OFFSET:
            return garnet_cl_copy_info(&memobj->offset, sizeof(memobj->offset), param_value_size, param_value,
                                       param_value_size_ret);
        case CL_MEM_USES_SVM_POINTER: {
            const cl_bool b = CL_FALSE;
            return garnet_cl_copy_info(&b, sizeof(b), param_value_size, param_value, param_value_size_ret);
        }
        case CL_MEM_PROPERTIES:
            return garnet_cl_copy_info(memobj->properties, memobj->property_count * sizeof(cl_mem_properties),
                                       param_value_size, param_value, param_value_size_ret);
        default:
            return CL_INVALID_VALUE;
    }
}

cl_int clGetImageInfo(cl_mem image, cl_image_info param_name, size_t param_value_size, void *param_value,
                      size_t *param_value_size_ret) {
    if (!garnet_cl_valid_mem(image) || !image->is_image) return CL_INVALID_MEM_OBJECT;
    switch (param_name) {
        case CL_IMAGE_FORMAT:
            return garnet_cl_copy_info(&image->img_format, sizeof(image->img_format), param_value_size, param_value,
                                       param_value_size_ret);
        case CL_IMAGE_ELEMENT_SIZE:
            return garnet_cl_copy_info(&image->img_elem_size, sizeof(image->img_elem_size), param_value_size,
                                       param_value, param_value_size_ret);
        case CL_IMAGE_ROW_PITCH:
            return garnet_cl_copy_info(&image->img_row_pitch, sizeof(image->img_row_pitch), param_value_size,
                                       param_value, param_value_size_ret);
        case CL_IMAGE_SLICE_PITCH:
            return garnet_cl_copy_info(&image->img_slice_pitch, sizeof(image->img_slice_pitch), param_value_size,
                                       param_value, param_value_size_ret);
        case CL_IMAGE_WIDTH: {
            const size_t v = image->vk_img.width;
            return garnet_cl_copy_info(&v, sizeof(v), param_value_size, param_value, param_value_size_ret);
        }
        case CL_IMAGE_HEIGHT: {
            const size_t v = image->vk_img.height;
            return garnet_cl_copy_info(&v, sizeof(v), param_value_size, param_value, param_value_size_ret);
        }
        case CL_IMAGE_DEPTH: {
            const size_t v = image->vk_img.depth;
            return garnet_cl_copy_info(&v, sizeof(v), param_value_size, param_value, param_value_size_ret);
        }
        case CL_IMAGE_ARRAY_SIZE: {
            const size_t v = image->vk_img.array_layers;
            return garnet_cl_copy_info(&v, sizeof(v), param_value_size, param_value, param_value_size_ret);
        }
        case CL_IMAGE_BUFFER: {
            const cl_mem b = NULL;
            return garnet_cl_copy_info(&b, sizeof(b), param_value_size, param_value, param_value_size_ret);
        }
        case CL_IMAGE_NUM_MIP_LEVELS:
        case CL_IMAGE_NUM_SAMPLES: {
            const cl_uint v = 0u;
            return garnet_cl_copy_info(&v, sizeof(v), param_value_size, param_value, param_value_size_ret);
        }
        default:
            return CL_INVALID_VALUE;
    }
}

/* Buffer transfer & map commands */

cl_int clEnqueueReadBuffer(cl_command_queue command_queue, cl_mem buffer, cl_bool blocking_read, size_t offset,
                           size_t size, void *ptr, cl_uint num_events_in_wait_list, const cl_event *event_wait_list,
                           cl_event *event) {
    (void)blocking_read;
    if (!garnet_cl_valid_queue(command_queue)) return CL_INVALID_COMMAND_QUEUE;
    if (!garnet_cl_valid_mem(buffer) || buffer->is_image) return CL_INVALID_MEM_OBJECT;
    if (buffer->context != command_queue->context) return CL_INVALID_CONTEXT;
    if ((buffer->flags & (CL_MEM_HOST_WRITE_ONLY | CL_MEM_HOST_NO_ACCESS)) != 0u) return CL_INVALID_OPERATION;
    if (!ptr || size == 0u || range_overflow(offset, size, buffer->size)) return CL_INVALID_VALUE;

    const cl_ulong q_ns = garnet_cl_monotonic_ns();
    const cl_int werr = garnet_cl_wait_event_list(command_queue->context, num_events_in_wait_list, event_wait_list);
    if (werr != CL_SUCCESS) return werr;

    size_t base_off = 0u;
    garnet_vk_buffer *vk_buf = mem_backing_vk_buf(buffer, &base_off);
    const cl_ulong sub_ns = garnet_cl_monotonic_ns();
    garnet_vk_dispatch_timestamps ts;
    const bool profile = (command_queue->properties & CL_QUEUE_PROFILING_ENABLE) != 0u;
    if (!garnet_vk_buffer_read(command_queue->device->vk, vk_buf, base_off + offset, size, ptr, profile, &ts)) {
        return CL_OUT_OF_RESOURCES;
    }

    if (event) {
        *event = garnet_cl_event_create_completed(command_queue, CL_COMMAND_READ_BUFFER, q_ns, sub_ns, &ts);
        if (!*event) return CL_OUT_OF_HOST_MEMORY;
    }
    return CL_SUCCESS;
}

cl_int clEnqueueWriteBuffer(cl_command_queue command_queue, cl_mem buffer, cl_bool blocking_write, size_t offset,
                            size_t size, const void *ptr, cl_uint num_events_in_wait_list,
                            const cl_event *event_wait_list, cl_event *event) {
    (void)blocking_write;
    if (!garnet_cl_valid_queue(command_queue)) return CL_INVALID_COMMAND_QUEUE;
    if (!garnet_cl_valid_mem(buffer) || buffer->is_image) return CL_INVALID_MEM_OBJECT;
    if (buffer->context != command_queue->context) return CL_INVALID_CONTEXT;
    if ((buffer->flags & (CL_MEM_HOST_READ_ONLY | CL_MEM_HOST_NO_ACCESS)) != 0u) return CL_INVALID_OPERATION;
    if (!ptr || size == 0u || range_overflow(offset, size, buffer->size)) return CL_INVALID_VALUE;

    const cl_ulong q_ns = garnet_cl_monotonic_ns();
    const cl_int werr = garnet_cl_wait_event_list(command_queue->context, num_events_in_wait_list, event_wait_list);
    if (werr != CL_SUCCESS) return werr;

    size_t base_off = 0u;
    garnet_vk_buffer *vk_buf = mem_backing_vk_buf(buffer, &base_off);
    const cl_ulong sub_ns = garnet_cl_monotonic_ns();
    garnet_vk_dispatch_timestamps ts;
    const bool profile = (command_queue->properties & CL_QUEUE_PROFILING_ENABLE) != 0u;
    if (!garnet_vk_buffer_write(command_queue->device->vk, vk_buf, base_off + offset, size, ptr, profile, &ts)) {
        return CL_OUT_OF_RESOURCES;
    }

    if (event) {
        *event = garnet_cl_event_create_completed(command_queue, CL_COMMAND_WRITE_BUFFER, q_ns, sub_ns, &ts);
        if (!*event) return CL_OUT_OF_HOST_MEMORY;
    }
    return CL_SUCCESS;
}

cl_int clEnqueueCopyBuffer(cl_command_queue command_queue, cl_mem src_buffer, cl_mem dst_buffer, size_t src_offset,
                           size_t dst_offset, size_t size, cl_uint num_events_in_wait_list,
                           const cl_event *event_wait_list, cl_event *event) {
    if (!garnet_cl_valid_queue(command_queue)) return CL_INVALID_COMMAND_QUEUE;
    if (!garnet_cl_valid_mem(src_buffer) || src_buffer->is_image || !garnet_cl_valid_mem(dst_buffer) ||
        dst_buffer->is_image) {
        return CL_INVALID_MEM_OBJECT;
    }
    if (src_buffer->context != command_queue->context || dst_buffer->context != command_queue->context) {
        return CL_INVALID_CONTEXT;
    }
    if (size == 0u || range_overflow(src_offset, size, src_buffer->size) ||
        range_overflow(dst_offset, size, dst_buffer->size)) {
        return CL_INVALID_VALUE;
    }

    size_t src_base = 0u, dst_base = 0u;
    garnet_vk_buffer *vk_src = mem_backing_vk_buf(src_buffer, &src_base);
    garnet_vk_buffer *vk_dst = mem_backing_vk_buf(dst_buffer, &dst_base);
    if (vk_src == vk_dst) {
        const size_t s0 = src_base + src_offset;
        const size_t d0 = dst_base + dst_offset;
        if (s0 < d0 + size && d0 < s0 + size) return CL_MEM_COPY_OVERLAP;
    }

    const cl_ulong q_ns = garnet_cl_monotonic_ns();
    const cl_int werr = garnet_cl_wait_event_list(command_queue->context, num_events_in_wait_list, event_wait_list);
    if (werr != CL_SUCCESS) return werr;

    const cl_ulong sub_ns = garnet_cl_monotonic_ns();
    garnet_vk_dispatch_timestamps ts;
    const bool profile = (command_queue->properties & CL_QUEUE_PROFILING_ENABLE) != 0u;
    if (!garnet_vk_buffer_copy(command_queue->device->vk, vk_src, src_base + src_offset, vk_dst, dst_base + dst_offset,
                               size, profile, &ts)) {
        return CL_OUT_OF_RESOURCES;
    }

    if (event) {
        *event = garnet_cl_event_create_completed(command_queue, CL_COMMAND_COPY_BUFFER, q_ns, sub_ns, &ts);
        if (!*event) return CL_OUT_OF_HOST_MEMORY;
    }
    return CL_SUCCESS;
}

static bool valid_pattern_size(size_t ps) {
    return ps == 1u || ps == 2u || ps == 4u || ps == 8u || ps == 16u || ps == 32u || ps == 64u || ps == 128u;
}

cl_int clEnqueueFillBuffer(cl_command_queue command_queue, cl_mem buffer, const void *pattern, size_t pattern_size,
                           size_t offset, size_t size, cl_uint num_events_in_wait_list, const cl_event *event_wait_list,
                           cl_event *event) {
    if (!garnet_cl_valid_queue(command_queue)) return CL_INVALID_COMMAND_QUEUE;
    if (!garnet_cl_valid_mem(buffer) || buffer->is_image) return CL_INVALID_MEM_OBJECT;
    if (buffer->context != command_queue->context) return CL_INVALID_CONTEXT;
    if (!pattern || !valid_pattern_size(pattern_size) || size == 0u || (offset % pattern_size) != 0u ||
        (size % pattern_size) != 0u || range_overflow(offset, size, buffer->size)) {
        return CL_INVALID_VALUE;
    }

    const cl_ulong q_ns = garnet_cl_monotonic_ns();
    const cl_int werr = garnet_cl_wait_event_list(command_queue->context, num_events_in_wait_list, event_wait_list);
    if (werr != CL_SUCCESS) return werr;

    size_t base_off = 0u;
    garnet_vk_buffer *vk_buf = mem_backing_vk_buf(buffer, &base_off);
    const cl_ulong sub_ns = garnet_cl_monotonic_ns();
    garnet_vk_dispatch_timestamps ts;
    const bool profile = (command_queue->properties & CL_QUEUE_PROFILING_ENABLE) != 0u;
    if (!garnet_vk_buffer_fill(command_queue->device->vk, vk_buf, base_off + offset, size, pattern, pattern_size,
                               profile, &ts)) {
        return CL_OUT_OF_RESOURCES;
    }

    if (event) {
        *event = garnet_cl_event_create_completed(command_queue, CL_COMMAND_FILL_BUFFER, q_ns, sub_ns, &ts);
        if (!*event) return CL_OUT_OF_HOST_MEMORY;
    }
    return CL_SUCCESS;
}

static bool rect_bounds_ok(const size_t origin[3], const size_t region[3], size_t row_pitch, size_t slice_pitch,
                           size_t total_size, size_t *eff_row_out, size_t *eff_slice_out) {
    if (!origin || !region || region[0] == 0u || region[1] == 0u || region[2] == 0u) return false;
    const size_t rp = row_pitch ? row_pitch : region[0];
    if (rp < region[0]) return false;
    if (region[1] > SIZE_MAX / rp) return false;
    const size_t sp = slice_pitch ? slice_pitch : (rp * region[1]);
    if (sp < rp * region[1]) return false;

    const size_t last_z = origin[2] + region[2] - 1u;
    const size_t last_y = origin[1] + region[1] - 1u;
    if (last_z < origin[2] || last_y < origin[1]) return false;
    if (sp > 0u && last_z > SIZE_MAX / sp) return false;
    if (rp > 0u && last_y > SIZE_MAX / rp) return false;
    const size_t z_off = last_z * sp;
    const size_t y_off = last_y * rp;
    if (z_off > SIZE_MAX - y_off) return false;
    const size_t base = z_off + y_off;
    if (base > SIZE_MAX - origin[0] || base + origin[0] > SIZE_MAX - region[0]) return false;
    if (base + origin[0] + region[0] > total_size) return false;

    *eff_row_out = rp;
    *eff_slice_out = sp;
    return true;
}

cl_int clEnqueueReadBufferRect(cl_command_queue command_queue, cl_mem buffer, cl_bool blocking_read,
                               const size_t *buffer_origin, const size_t *host_origin, const size_t *region,
                               size_t buffer_row_pitch, size_t buffer_slice_pitch, size_t host_row_pitch,
                               size_t host_slice_pitch, void *ptr, cl_uint num_events_in_wait_list,
                               const cl_event *event_wait_list, cl_event *event) {
    (void)blocking_read;
    if (!garnet_cl_valid_queue(command_queue)) return CL_INVALID_COMMAND_QUEUE;
    if (!garnet_cl_valid_mem(buffer) || buffer->is_image) return CL_INVALID_MEM_OBJECT;
    if (buffer->context != command_queue->context) return CL_INVALID_CONTEXT;
    if (!ptr || !buffer_origin || !host_origin || !region) return CL_INVALID_VALUE;

    size_t buf_rp = 0u, buf_sp = 0u, host_rp = 0u, host_sp = 0u;
    if (!rect_bounds_ok(buffer_origin, region, buffer_row_pitch, buffer_slice_pitch, buffer->size, &buf_rp, &buf_sp) ||
        !rect_bounds_ok(host_origin, region, host_row_pitch, host_slice_pitch, SIZE_MAX, &host_rp, &host_sp)) {
        return CL_INVALID_VALUE;
    }

    const cl_ulong q_ns = garnet_cl_monotonic_ns();
    const cl_int werr = garnet_cl_wait_event_list(command_queue->context, num_events_in_wait_list, event_wait_list);
    if (werr != CL_SUCCESS) return werr;

    size_t base_off = 0u;
    garnet_vk_buffer *vk_buf = mem_backing_vk_buf(buffer, &base_off);
    const cl_ulong sub_ns = garnet_cl_monotonic_ns();
    for (size_t z = 0u; z < region[2]; ++z) {
        for (size_t y = 0u; y < region[1]; ++y) {
            const size_t boff =
                base_off + (buffer_origin[2] + z) * buf_sp + (buffer_origin[1] + y) * buf_rp + buffer_origin[0];
            const size_t hoff = (host_origin[2] + z) * host_sp + (host_origin[1] + y) * host_rp + host_origin[0];
            if (!garnet_vk_buffer_read(command_queue->device->vk, vk_buf, boff, region[0], (uint8_t *)ptr + hoff, false,
                                       NULL)) {
                return CL_OUT_OF_RESOURCES;
            }
        }
    }
    if (event) {
        *event = garnet_cl_event_create_completed(command_queue, CL_COMMAND_READ_BUFFER_RECT, q_ns, sub_ns, NULL);
        if (!*event) return CL_OUT_OF_HOST_MEMORY;
    }
    return CL_SUCCESS;
}

cl_int clEnqueueWriteBufferRect(cl_command_queue command_queue, cl_mem buffer, cl_bool blocking_write,
                                const size_t *buffer_origin, const size_t *host_origin, const size_t *region,
                                size_t buffer_row_pitch, size_t buffer_slice_pitch, size_t host_row_pitch,
                                size_t host_slice_pitch, const void *ptr, cl_uint num_events_in_wait_list,
                                const cl_event *event_wait_list, cl_event *event) {
    (void)blocking_write;
    if (!garnet_cl_valid_queue(command_queue)) return CL_INVALID_COMMAND_QUEUE;
    if (!garnet_cl_valid_mem(buffer) || buffer->is_image) return CL_INVALID_MEM_OBJECT;
    if (buffer->context != command_queue->context) return CL_INVALID_CONTEXT;
    if (!ptr || !buffer_origin || !host_origin || !region) return CL_INVALID_VALUE;

    size_t buf_rp = 0u, buf_sp = 0u, host_rp = 0u, host_sp = 0u;
    if (!rect_bounds_ok(buffer_origin, region, buffer_row_pitch, buffer_slice_pitch, buffer->size, &buf_rp, &buf_sp) ||
        !rect_bounds_ok(host_origin, region, host_row_pitch, host_slice_pitch, SIZE_MAX, &host_rp, &host_sp)) {
        return CL_INVALID_VALUE;
    }

    const cl_ulong q_ns = garnet_cl_monotonic_ns();
    const cl_int werr = garnet_cl_wait_event_list(command_queue->context, num_events_in_wait_list, event_wait_list);
    if (werr != CL_SUCCESS) return werr;

    size_t base_off = 0u;
    garnet_vk_buffer *vk_buf = mem_backing_vk_buf(buffer, &base_off);
    const cl_ulong sub_ns = garnet_cl_monotonic_ns();
    for (size_t z = 0u; z < region[2]; ++z) {
        for (size_t y = 0u; y < region[1]; ++y) {
            const size_t boff =
                base_off + (buffer_origin[2] + z) * buf_sp + (buffer_origin[1] + y) * buf_rp + buffer_origin[0];
            const size_t hoff = (host_origin[2] + z) * host_sp + (host_origin[1] + y) * host_rp + host_origin[0];
            if (!garnet_vk_buffer_write(command_queue->device->vk, vk_buf, boff, region[0],
                                        (const uint8_t *)ptr + hoff, false, NULL)) {
                return CL_OUT_OF_RESOURCES;
            }
        }
    }
    if (event) {
        *event = garnet_cl_event_create_completed(command_queue, CL_COMMAND_WRITE_BUFFER_RECT, q_ns, sub_ns, NULL);
        if (!*event) return CL_OUT_OF_HOST_MEMORY;
    }
    return CL_SUCCESS;
}

cl_int clEnqueueCopyBufferRect(cl_command_queue command_queue, cl_mem src_buffer, cl_mem dst_buffer,
                               const size_t *src_origin, const size_t *dst_origin, const size_t *region,
                               size_t src_row_pitch, size_t src_slice_pitch, size_t dst_row_pitch,
                               size_t dst_slice_pitch, cl_uint num_events_in_wait_list, const cl_event *event_wait_list,
                               cl_event *event) {
    if (!garnet_cl_valid_queue(command_queue)) return CL_INVALID_COMMAND_QUEUE;
    if (!garnet_cl_valid_mem(src_buffer) || src_buffer->is_image || !garnet_cl_valid_mem(dst_buffer) ||
        dst_buffer->is_image) {
        return CL_INVALID_MEM_OBJECT;
    }
    if (src_buffer->context != command_queue->context || dst_buffer->context != command_queue->context) {
        return CL_INVALID_CONTEXT;
    }
    size_t srp = 0u, ssp = 0u, drp = 0u, dsp = 0u;
    if (!rect_bounds_ok(src_origin, region, src_row_pitch, src_slice_pitch, src_buffer->size, &srp, &ssp) ||
        !rect_bounds_ok(dst_origin, region, dst_row_pitch, dst_slice_pitch, dst_buffer->size, &drp, &dsp)) {
        return CL_INVALID_VALUE;
    }

    const cl_ulong q_ns = garnet_cl_monotonic_ns();
    const cl_int werr = garnet_cl_wait_event_list(command_queue->context, num_events_in_wait_list, event_wait_list);
    if (werr != CL_SUCCESS) return werr;

    size_t sbase = 0u, dbase = 0u;
    garnet_vk_buffer *vk_src = mem_backing_vk_buf(src_buffer, &sbase);
    garnet_vk_buffer *vk_dst = mem_backing_vk_buf(dst_buffer, &dbase);
    const cl_ulong sub_ns = garnet_cl_monotonic_ns();
    for (size_t z = 0u; z < region[2]; ++z) {
        for (size_t y = 0u; y < region[1]; ++y) {
            const size_t soff = sbase + (src_origin[2] + z) * ssp + (src_origin[1] + y) * srp + src_origin[0];
            const size_t doff = dbase + (dst_origin[2] + z) * dsp + (dst_origin[1] + y) * drp + dst_origin[0];
            if (!garnet_vk_buffer_copy(command_queue->device->vk, vk_src, soff, vk_dst, doff, region[0], false, NULL)) {
                return CL_OUT_OF_RESOURCES;
            }
        }
    }
    if (event) {
        *event = garnet_cl_event_create_completed(command_queue, CL_COMMAND_COPY_BUFFER_RECT, q_ns, sub_ns, NULL);
        if (!*event) return CL_OUT_OF_HOST_MEMORY;
    }
    return CL_SUCCESS;
}

static cl_int check_map_flags(cl_mem mem, cl_map_flags flags) {
    const cl_map_flags valid = CL_MAP_READ | CL_MAP_WRITE | CL_MAP_WRITE_INVALIDATE_REGION;
    if (flags == 0u || (flags & ~valid) != 0u ||
        ((flags & CL_MAP_WRITE_INVALIDATE_REGION) != 0u && (flags & (CL_MAP_READ | CL_MAP_WRITE)) != 0u)) {
        return CL_INVALID_VALUE;
    }
    if ((flags & CL_MAP_READ) != 0u && (mem->flags & (CL_MEM_HOST_WRITE_ONLY | CL_MEM_HOST_NO_ACCESS)) != 0u) {
        return CL_INVALID_OPERATION;
    }
    if ((flags & (CL_MAP_WRITE | CL_MAP_WRITE_INVALIDATE_REGION)) != 0u &&
        (mem->flags & (CL_MEM_HOST_READ_ONLY | CL_MEM_HOST_NO_ACCESS)) != 0u) {
        return CL_INVALID_OPERATION;
    }
    return CL_SUCCESS;
}

static bool add_mapping(cl_mem mem, const garnet_cl_mem_mapping *entry) {
    bool added = false;
    pthread_mutex_lock(&mem->lock);
    for (uint32_t i = 0u; i < GARNET_CL_MAX_ACTIVE_MAPS && !added; ++i) {
        if (mem->mappings[i].active) continue;
        mem->mappings[i] = *entry;
        mem->map_count++;
        added = true;
    }
    pthread_mutex_unlock(&mem->lock);
    return added;
}

void *clEnqueueMapBuffer(cl_command_queue command_queue, cl_mem buffer, cl_bool blocking_map, cl_map_flags map_flags,
                         size_t offset, size_t size, cl_uint num_events_in_wait_list, const cl_event *event_wait_list,
                         cl_event *event, cl_int *errcode_ret) {
    (void)blocking_map;
    if (!garnet_cl_valid_queue(command_queue)) {
        if (errcode_ret) *errcode_ret = CL_INVALID_COMMAND_QUEUE;
        return NULL;
    }
    if (!garnet_cl_valid_mem(buffer) || buffer->is_image) {
        if (errcode_ret) *errcode_ret = CL_INVALID_MEM_OBJECT;
        return NULL;
    }
    if (buffer->context != command_queue->context) {
        if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT;
        return NULL;
    }
    cl_int ferr = check_map_flags(buffer, map_flags);
    if (size == 0u || range_overflow(offset, size, buffer->size)) ferr = CL_INVALID_VALUE;
    if (ferr != CL_SUCCESS) {
        if (errcode_ret) *errcode_ret = ferr;
        return NULL;
    }

    const cl_ulong q_ns = garnet_cl_monotonic_ns();
    const cl_int werr = garnet_cl_wait_event_list(command_queue->context, num_events_in_wait_list, event_wait_list);
    if (werr != CL_SUCCESS) {
        if (errcode_ret) *errcode_ret = werr;
        return NULL;
    }

    size_t base_off = 0u;
    garnet_vk_buffer *vk_buf = mem_backing_vk_buf(buffer, &base_off);
    void *mapped = NULL;
    bool owns_alloc = false;

    if (buffer->host_ptr) {
        mapped = (uint8_t *)buffer->host_ptr + offset;
        if ((map_flags & CL_MAP_WRITE_INVALIDATE_REGION) == 0u) {
            if (!garnet_vk_buffer_read(command_queue->device->vk, vk_buf, base_off + offset, size, mapped, false,
                                       NULL)) {
                if (errcode_ret) *errcode_ret = CL_MAP_FAILURE;
                return NULL;
            }
        }
    } else if (vk_buf->mapped_ptr) {
        mapped = (uint8_t *)vk_buf->mapped_ptr + base_off + offset;
    } else {
        mapped = malloc(size);
        if (!mapped) {
            if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY;
            return NULL;
        }
        owns_alloc = true;
        if ((map_flags & CL_MAP_WRITE_INVALIDATE_REGION) == 0u) {
            if (!garnet_vk_buffer_read(command_queue->device->vk, vk_buf, base_off + offset, size, mapped, false,
                                       NULL)) {
                free(mapped);
                if (errcode_ret) *errcode_ret = CL_MAP_FAILURE;
                return NULL;
            }
        }
    }

    const garnet_cl_mem_mapping entry = {
        .active = true, .host_ptr = mapped, .owns_alloc = owns_alloc, .offset = offset, .size = size, .flags = map_flags
    };
    if (!add_mapping(buffer, &entry)) {
        if (owns_alloc) free(mapped);
        if (errcode_ret) *errcode_ret = CL_OUT_OF_RESOURCES;
        return NULL;
    }

    if (event) {
        *event = garnet_cl_event_create_completed(command_queue, CL_COMMAND_MAP_BUFFER, q_ns, garnet_cl_monotonic_ns(),
                                                  NULL);
        if (!*event) {
            if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY;
            return mapped;
        }
    }
    if (errcode_ret) *errcode_ret = CL_SUCCESS;
    return mapped;
}

cl_int clEnqueueUnmapMemObject(cl_command_queue command_queue, cl_mem memobj, void *mapped_ptr,
                               cl_uint num_events_in_wait_list, const cl_event *event_wait_list, cl_event *event) {
    if (!garnet_cl_valid_queue(command_queue)) return CL_INVALID_COMMAND_QUEUE;
    if (!garnet_cl_valid_mem(memobj)) return CL_INVALID_MEM_OBJECT;
    if (memobj->context != command_queue->context) return CL_INVALID_CONTEXT;
    if (!mapped_ptr) return CL_INVALID_VALUE;

    const cl_ulong q_ns = garnet_cl_monotonic_ns();
    const cl_int werr = garnet_cl_wait_event_list(command_queue->context, num_events_in_wait_list, event_wait_list);
    if (werr != CL_SUCCESS) return werr;

    garnet_cl_mem_mapping found;
    memset(&found, 0, sizeof(found));
    pthread_mutex_lock(&memobj->lock);
    for (uint32_t i = 0u; i < GARNET_CL_MAX_ACTIVE_MAPS; ++i) {
        if (memobj->mappings[i].active && memobj->mappings[i].host_ptr == mapped_ptr) {
            found = memobj->mappings[i];
            memobj->mappings[i].active = false;
            memobj->map_count--;
            break;
        }
    }
    pthread_mutex_unlock(&memobj->lock);

    if (!found.active) return CL_INVALID_VALUE;

    const cl_ulong sub_ns = garnet_cl_monotonic_ns();
    bool ok = true;
    const bool written = (found.flags & (CL_MAP_WRITE | CL_MAP_WRITE_INVALIDATE_REGION)) != 0u;
    if (memobj->is_image && written) {
        ok = garnet_vk_image_transfer(command_queue->device->vk, &memobj->vk_img, found.origin, found.region,
                                      found.row_pitch, found.slice_pitch, found.host_ptr, true, false, NULL);
    } else if (written) {
        size_t base_off = 0u;
        garnet_vk_buffer *vk_buf = mem_backing_vk_buf(memobj, &base_off);
        if (found.owns_alloc || memobj->host_ptr != NULL) {
            ok = garnet_vk_buffer_write(command_queue->device->vk, vk_buf, base_off + found.offset, found.size,
                                        found.host_ptr, false, NULL);
        }
    }
    if (found.owns_alloc) free(found.host_ptr);
    if (!ok) return CL_OUT_OF_RESOURCES;

    if (event) {
        *event = garnet_cl_event_create_completed(command_queue, CL_COMMAND_UNMAP_MEM_OBJECT, q_ns, sub_ns, NULL);
        if (!*event) return CL_OUT_OF_HOST_MEMORY;
    }
    return CL_SUCCESS;
}

/* Image transfer commands */

/* Checks a region and writes it with layers in the third coordinate; OpenCL counts the layers of a
 * 1D array in the second. */
static bool image_box(const garnet_vk_image *img, const size_t *cl_origin, const size_t *cl_region, size_t origin[3],
                      size_t region[3]) {
    if (!cl_origin || !cl_region) return false;
    memcpy(origin, cl_origin, 3u * sizeof(size_t));
    memcpy(region, cl_region, 3u * sizeof(size_t));
    if (img->is_array && img->image_type == VK_IMAGE_TYPE_1D) {
        if (origin[2] != 0u || region[2] != 1u) return false;
        origin[2] = origin[1];
        region[2] = region[1];
        origin[1] = 0u;
        region[1] = 1u;
    }
    if (region[0] == 0u || region[1] == 0u || region[2] == 0u) return false;
    if (range_overflow(origin[0], region[0], img->width)) return false;
    if (range_overflow(origin[1], region[1], img->height)) return false;
    if (range_overflow(origin[2], region[2], img->is_array ? img->array_layers : img->depth)) return false;
    return true;
}

cl_int clEnqueueReadImage(cl_command_queue command_queue, cl_mem image, cl_bool blocking_read, const size_t *origin,
                          const size_t *region, size_t row_pitch, size_t slice_pitch, void *ptr,
                          cl_uint num_events_in_wait_list, const cl_event *event_wait_list, cl_event *event) {
    (void)blocking_read;
    if (!garnet_cl_valid_queue(command_queue)) return CL_INVALID_COMMAND_QUEUE;
    if (!garnet_cl_valid_mem(image) || !image->is_image) return CL_INVALID_MEM_OBJECT;
    if (image->context != command_queue->context) return CL_INVALID_CONTEXT;
    size_t at[3], extent[3];
    if (!ptr || !image_box(&image->vk_img, origin, region, at, extent)) return CL_INVALID_VALUE;

    const cl_ulong q_ns = garnet_cl_monotonic_ns();
    const cl_int werr = garnet_cl_wait_event_list(command_queue->context, num_events_in_wait_list, event_wait_list);
    if (werr != CL_SUCCESS) return werr;

    const cl_ulong sub_ns = garnet_cl_monotonic_ns();
    garnet_vk_dispatch_timestamps ts;
    const bool profile = (command_queue->properties & CL_QUEUE_PROFILING_ENABLE) != 0u;
    if (!garnet_vk_image_transfer(command_queue->device->vk, &image->vk_img, at, extent, row_pitch, slice_pitch,
                                  ptr, false, profile, &ts)) {
        return CL_OUT_OF_RESOURCES;
    }

    if (event) {
        *event = garnet_cl_event_create_completed(command_queue, CL_COMMAND_READ_IMAGE, q_ns, sub_ns, &ts);
        if (!*event) return CL_OUT_OF_HOST_MEMORY;
    }
    return CL_SUCCESS;
}

cl_int clEnqueueWriteImage(cl_command_queue command_queue, cl_mem image, cl_bool blocking_write, const size_t *origin,
                           const size_t *region, size_t input_row_pitch, size_t input_slice_pitch, const void *ptr,
                           cl_uint num_events_in_wait_list, const cl_event *event_wait_list, cl_event *event) {
    (void)blocking_write;
    if (!garnet_cl_valid_queue(command_queue)) return CL_INVALID_COMMAND_QUEUE;
    if (!garnet_cl_valid_mem(image) || !image->is_image) return CL_INVALID_MEM_OBJECT;
    if (image->context != command_queue->context) return CL_INVALID_CONTEXT;
    size_t at[3], extent[3];
    if (!ptr || !image_box(&image->vk_img, origin, region, at, extent)) return CL_INVALID_VALUE;

    const cl_ulong q_ns = garnet_cl_monotonic_ns();
    const cl_int werr = garnet_cl_wait_event_list(command_queue->context, num_events_in_wait_list, event_wait_list);
    if (werr != CL_SUCCESS) return werr;

    const cl_ulong sub_ns = garnet_cl_monotonic_ns();
    garnet_vk_dispatch_timestamps ts;
    const bool profile = (command_queue->properties & CL_QUEUE_PROFILING_ENABLE) != 0u;
    if (!garnet_vk_image_transfer(command_queue->device->vk, &image->vk_img, at, extent, input_row_pitch,
                                  input_slice_pitch, (void *)ptr, true, profile, &ts)) {
        return CL_OUT_OF_RESOURCES;
    }

    if (event) {
        *event = garnet_cl_event_create_completed(command_queue, CL_COMMAND_WRITE_IMAGE, q_ns, sub_ns, &ts);
        if (!*event) return CL_OUT_OF_HOST_MEMORY;
    }
    return CL_SUCCESS;
}

cl_int clEnqueueCopyImage(cl_command_queue command_queue, cl_mem src_image, cl_mem dst_image, const size_t *src_origin,
                          const size_t *dst_origin, const size_t *region, cl_uint num_events_in_wait_list,
                          const cl_event *event_wait_list, cl_event *event) {
    if (!garnet_cl_valid_queue(command_queue)) return CL_INVALID_COMMAND_QUEUE;
    if (!garnet_cl_valid_mem(src_image) || !src_image->is_image || !garnet_cl_valid_mem(dst_image) ||
        !dst_image->is_image) {
        return CL_INVALID_MEM_OBJECT;
    }
    if (src_image->context != command_queue->context || dst_image->context != command_queue->context) {
        return CL_INVALID_CONTEXT;
    }
    if (src_image->img_format.image_channel_order != dst_image->img_format.image_channel_order ||
        src_image->img_format.image_channel_data_type != dst_image->img_format.image_channel_data_type) {
        return CL_IMAGE_FORMAT_MISMATCH;
    }
    size_t from[3], to[3], extent[3], dst_extent[3];
    if (!image_box(&src_image->vk_img, src_origin, region, from, extent) ||
        !image_box(&dst_image->vk_img, dst_origin, region, to, dst_extent) ||
        memcmp(extent, dst_extent, sizeof(extent)) != 0) {
        return CL_INVALID_VALUE;
    }

    const cl_ulong q_ns = garnet_cl_monotonic_ns();
    const cl_int werr = garnet_cl_wait_event_list(command_queue->context, num_events_in_wait_list, event_wait_list);
    if (werr != CL_SUCCESS) return werr;

    const cl_ulong sub_ns = garnet_cl_monotonic_ns();
    garnet_vk_dispatch_timestamps ts;
    const bool profile = (command_queue->properties & CL_QUEUE_PROFILING_ENABLE) != 0u;
    if (!garnet_vk_image_copy(command_queue->device->vk, &src_image->vk_img, from, &dst_image->vk_img, to,
                              extent, profile, &ts)) {
        return CL_OUT_OF_RESOURCES;
    }

    if (event) {
        *event = garnet_cl_event_create_completed(command_queue, CL_COMMAND_COPY_IMAGE, q_ns, sub_ns, &ts);
        if (!*event) return CL_OUT_OF_HOST_MEMORY;
    }
    return CL_SUCCESS;
}

static uint16_t half_from_float(float value) {
    uint32_t f;
    memcpy(&f, &value, sizeof(f));
    const uint16_t sign = (uint16_t)(f >> 16u & 0x8000u);
    const uint32_t mag = f & 0x7fffffffu;
    if (mag > 0x7f800000u) return sign | 0x7e00u;
    if (mag >= 0x477ff000u) return sign | 0x7c00u; /* rounds to 65536 or more */
    if (mag < 0x33000000u) return sign;            /* below half the smallest denormal */
    uint32_t mant = mag & 0x7fffffu, shift = 13u, base = (mag >> 23u) - 112u;
    if (mag < 0x38800000u) {
        mant |= 0x800000u;
        shift = 126u - (mag >> 23u);
        base = 0u;
    }
    uint32_t half = (base << 10u) + (mant >> shift);
    const uint32_t rest = mant & ((1u << shift) - 1u), tie = 1u << (shift - 1u);
    if (rest > tie || (rest == tie && (half & 1u) != 0u)) half++;
    return sign | (uint16_t)half;
}

/* The bytes of one texel of the colour a fill command was given; returns their number. */
static size_t pack_fill_color(const cl_image_format *fmt, const void *color, uint8_t out[16]) {
    float f[4];
    int32_t i[4];
    uint32_t u[4];
    const size_t channels = fmt->image_channel_order == CL_R ? 1u : fmt->image_channel_order == CL_RG ? 2u : 4u;
    memcpy(f, color, channels * 4u);
    memcpy(i, color, channels * 4u);
    memcpy(u, color, channels * 4u);
    for (size_t c = 0u; c < channels; ++c) {
        const size_t at = fmt->image_channel_order == CL_BGRA && c < 3u ? 2u - c : c;
        switch (fmt->image_channel_data_type) {
            case CL_UNORM_INT8:
                out[at] = f[c] >= 1.0f ? 255u : f[c] > 0.0f ? (uint8_t)(f[c] * 255.0f + 0.5f) : 0u;
                break;
            case CL_UNSIGNED_INT8:
                out[at] = u[c] > 255u ? 255u : (uint8_t)u[c];
                break;
            case CL_SIGNED_INT8:
                out[at] = (uint8_t)(int8_t)(i[c] > 127 ? 127 : i[c] < -128 ? -128 : i[c]);
                break;
            case CL_HALF_FLOAT: {
                const uint16_t h = half_from_float(f[c]);
                memcpy(out + 2u * at, &h, sizeof(h));
                break;
            }
            default: /* 32-bit channels take the value as it is */
                memcpy(out + 4u * at, &u[c], sizeof(u[c]));
                break;
        }
    }
    return find_image_format(fmt)->elem_size;
}

cl_int clEnqueueFillImage(cl_command_queue command_queue, cl_mem image, const void *fill_color, const size_t *origin,
                          const size_t *region, cl_uint num_events_in_wait_list, const cl_event *event_wait_list,
                          cl_event *event) {
    if (!garnet_cl_valid_queue(command_queue)) return CL_INVALID_COMMAND_QUEUE;
    if (!garnet_cl_valid_mem(image) || !image->is_image) return CL_INVALID_MEM_OBJECT;
    if (image->context != command_queue->context) return CL_INVALID_CONTEXT;
    size_t at[3], extent[3];
    if (!fill_color || !image_box(&image->vk_img, origin, region, at, extent)) return CL_INVALID_VALUE;

    const cl_ulong q_ns = garnet_cl_monotonic_ns();
    const cl_int werr = garnet_cl_wait_event_list(command_queue->context, num_events_in_wait_list, event_wait_list);
    if (werr != CL_SUCCESS) return werr;

    uint8_t texel[16];
    const size_t size = pack_fill_color(&image->img_format, fill_color, texel);
    const size_t count = extent[0] * extent[1] * extent[2];
    uint8_t *texels = (uint8_t *)malloc(count * size);
    if (!texels) return CL_OUT_OF_HOST_MEMORY;
    for (size_t i = 0u; i < count; ++i) memcpy(texels + i * size, texel, size);

    const cl_ulong sub_ns = garnet_cl_monotonic_ns();
    garnet_vk_dispatch_timestamps ts;
    const bool profile = (command_queue->properties & CL_QUEUE_PROFILING_ENABLE) != 0u;
    const bool ok = garnet_vk_image_transfer(command_queue->device->vk, &image->vk_img, at, extent, 0u, 0u, texels,
                                             true, profile, &ts);
    free(texels);
    if (!ok) return CL_OUT_OF_RESOURCES;

    if (event) {
        *event = garnet_cl_event_create_completed(command_queue, CL_COMMAND_FILL_IMAGE, q_ns, sub_ns, &ts);
        if (!*event) return CL_OUT_OF_HOST_MEMORY;
    }
    return CL_SUCCESS;
}

static cl_int copy_image_buffer(cl_command_queue queue, cl_mem image, cl_mem buffer, const size_t *origin,
                                const size_t *region, size_t offset, bool to_image, cl_uint num_events,
                                const cl_event *events, cl_event *event) {
    if (!garnet_cl_valid_queue(queue)) return CL_INVALID_COMMAND_QUEUE;
    if (!garnet_cl_valid_mem(image) || !image->is_image || !garnet_cl_valid_mem(buffer) || buffer->is_image) {
        return CL_INVALID_MEM_OBJECT;
    }
    if (image->context != queue->context || buffer->context != queue->context) return CL_INVALID_CONTEXT;
    size_t at[3], extent[3];
    if (!image_box(&image->vk_img, origin, region, at, extent)) return CL_INVALID_VALUE;
    const size_t size = extent[0] * extent[1] * extent[2] * image->img_elem_size;
    if (range_overflow(offset, size, buffer->size)) return CL_INVALID_VALUE;

    const cl_ulong q_ns = garnet_cl_monotonic_ns();
    const cl_int werr = garnet_cl_wait_event_list(queue->context, num_events, events);
    if (werr != CL_SUCCESS) return werr;

    size_t base = 0u;
    garnet_vk_device *vk = queue->device->vk;
    garnet_vk_buffer *vk_buf = mem_backing_vk_buf(buffer, &base);
    base += offset;
    const cl_ulong sub_ns = garnet_cl_monotonic_ns();
    garnet_vk_dispatch_timestamps ts;
    memset(&ts, 0, sizeof(ts));
    const bool profile = (queue->properties & CL_QUEUE_PROFILING_ENABLE) != 0u;
    bool ok;
    if (base % image->img_elem_size == 0u) {
        ok = garnet_vk_image_buffer_copy(vk, &image->vk_img, at, extent, vk_buf, base, to_image, profile, &ts);
    } else { /* Vulkan wants the offset on a texel boundary, OpenCL does not */
        void *host = malloc(size);
        if (!host) return CL_OUT_OF_HOST_MEMORY;
        if (to_image) {
            ok = garnet_vk_buffer_read(vk, vk_buf, base, size, host, false, NULL) &&
                 garnet_vk_image_transfer(vk, &image->vk_img, at, extent, 0u, 0u, host, true, profile, &ts);
        } else {
            ok = garnet_vk_image_transfer(vk, &image->vk_img, at, extent, 0u, 0u, host, false, false, NULL) &&
                 garnet_vk_buffer_write(vk, vk_buf, base, size, host, profile, &ts);
        }
        free(host);
    }
    if (!ok) return CL_OUT_OF_RESOURCES;

    if (event) {
        *event = garnet_cl_event_create_completed(
            queue, to_image ? CL_COMMAND_COPY_BUFFER_TO_IMAGE : CL_COMMAND_COPY_IMAGE_TO_BUFFER, q_ns, sub_ns, &ts);
        if (!*event) return CL_OUT_OF_HOST_MEMORY;
    }
    return CL_SUCCESS;
}

cl_int clEnqueueCopyImageToBuffer(cl_command_queue command_queue, cl_mem src_image, cl_mem dst_buffer,
                                  const size_t *src_origin, const size_t *region, size_t dst_offset,
                                  cl_uint num_events_in_wait_list, const cl_event *event_wait_list, cl_event *event) {
    return copy_image_buffer(command_queue, src_image, dst_buffer, src_origin, region, dst_offset, false,
                             num_events_in_wait_list, event_wait_list, event);
}

cl_int clEnqueueCopyBufferToImage(cl_command_queue command_queue, cl_mem src_buffer, cl_mem dst_image,
                                  size_t src_offset, const size_t *dst_origin, const size_t *region,
                                  cl_uint num_events_in_wait_list, const cl_event *event_wait_list, cl_event *event) {
    return copy_image_buffer(command_queue, dst_image, src_buffer, dst_origin, region, src_offset, true,
                             num_events_in_wait_list, event_wait_list, event);
}

static cl_int map_image(cl_command_queue queue, cl_mem image, cl_map_flags flags, const size_t *origin,
                        const size_t *region, size_t *row_pitch, size_t *slice_pitch, cl_uint num_events,
                        const cl_event *events, cl_event *event, garnet_cl_mem_mapping *m) {
    if (!garnet_cl_valid_queue(queue)) return CL_INVALID_COMMAND_QUEUE;
    if (!garnet_cl_valid_mem(image) || !image->is_image) return CL_INVALID_MEM_OBJECT;
    if (image->context != queue->context) return CL_INVALID_CONTEXT;
    const cl_int ferr = check_map_flags(image, flags);
    if (ferr != CL_SUCCESS) return ferr;
    const bool has_slices = image->vk_img.is_array || image->vk_img.image_type == VK_IMAGE_TYPE_3D;
    if (!row_pitch || (has_slices && !slice_pitch) ||
        !image_box(&image->vk_img, origin, region, m->origin, m->region)) {
        return CL_INVALID_VALUE;
    }

    const cl_ulong q_ns = garnet_cl_monotonic_ns();
    const cl_int werr = garnet_cl_wait_event_list(queue->context, num_events, events);
    if (werr != CL_SUCCESS) return werr;

    m->active = true;
    m->flags = flags;
    if (image->host_ptr) {
        m->row_pitch = image->img_row_pitch;
        m->slice_pitch = image->img_slice_pitch;
        m->host_ptr = (uint8_t *)image->host_ptr + m->origin[2] * m->slice_pitch + m->origin[1] * m->row_pitch +
                      m->origin[0] * image->img_elem_size;
    } else {
        m->row_pitch = m->region[0] * image->img_elem_size;
        m->slice_pitch = m->row_pitch * m->region[1];
        m->host_ptr = malloc(m->slice_pitch * m->region[2]);
        if (!m->host_ptr) return CL_OUT_OF_HOST_MEMORY;
        m->owns_alloc = true;
    }
    cl_int err = CL_SUCCESS;
    if ((flags & CL_MAP_WRITE_INVALIDATE_REGION) == 0u &&
        !garnet_vk_image_transfer(queue->device->vk, &image->vk_img, m->origin, m->region, m->row_pitch,
                                  m->slice_pitch, m->host_ptr, false, false, NULL)) {
        err = CL_MAP_FAILURE;
    } else if (!add_mapping(image, m)) {
        err = CL_OUT_OF_RESOURCES;
    }
    if (err != CL_SUCCESS) {
        if (m->owns_alloc) free(m->host_ptr);
        return err;
    }
    *row_pitch = m->row_pitch;
    if (slice_pitch) *slice_pitch = has_slices ? m->slice_pitch : 0u;
    if (event) {
        *event = garnet_cl_event_create_completed(queue, CL_COMMAND_MAP_IMAGE, q_ns, garnet_cl_monotonic_ns(), NULL);
        if (!*event) { /* the caller gets no pointer to unmap */
            clEnqueueUnmapMemObject(queue, image, m->host_ptr, 0u, NULL, NULL);
            return CL_OUT_OF_HOST_MEMORY;
        }
    }
    return CL_SUCCESS;
}

void *clEnqueueMapImage(cl_command_queue command_queue, cl_mem image, cl_bool blocking_map, cl_map_flags map_flags,
                        const size_t *origin, const size_t *region, size_t *image_row_pitch, size_t *image_slice_pitch,
                        cl_uint num_events_in_wait_list, const cl_event *event_wait_list, cl_event *event,
                        cl_int *errcode_ret) {
    (void)blocking_map;
    garnet_cl_mem_mapping m;
    memset(&m, 0, sizeof(m));
    const cl_int err = map_image(command_queue, image, map_flags, origin, region, image_row_pitch, image_slice_pitch,
                                 num_events_in_wait_list, event_wait_list, event, &m);
    if (errcode_ret) *errcode_ret = err;
    return err == CL_SUCCESS ? m.host_ptr : NULL;
}

cl_int clEnqueueMigrateMemObjects(cl_command_queue command_queue, cl_uint num_mem_objects, const cl_mem *mem_objects,
                                  cl_mem_migration_flags flags, cl_uint num_events_in_wait_list,
                                  const cl_event *event_wait_list, cl_event *event) {
    (void)flags;
    if (!garnet_cl_valid_queue(command_queue)) return CL_INVALID_COMMAND_QUEUE;
    if (num_mem_objects == 0u || !mem_objects) return CL_INVALID_VALUE;
    for (cl_uint i = 0u; i < num_mem_objects; ++i) {
        if (!garnet_cl_valid_mem(mem_objects[i])) return CL_INVALID_MEM_OBJECT;
        if (mem_objects[i]->context != command_queue->context) return CL_INVALID_CONTEXT;
    }
    const cl_ulong q_ns = garnet_cl_monotonic_ns();
    const cl_int werr = garnet_cl_wait_event_list(command_queue->context, num_events_in_wait_list, event_wait_list);
    if (werr != CL_SUCCESS) return werr;
    if (event) {
        *event = garnet_cl_event_create_completed(command_queue, CL_COMMAND_MIGRATE_MEM_OBJECTS, q_ns,
                                                  garnet_cl_monotonic_ns(), NULL);
        if (!*event) return CL_OUT_OF_HOST_MEMORY;
    }
    return CL_SUCCESS;
}
