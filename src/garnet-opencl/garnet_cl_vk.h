#ifndef GARNET_CL_VK_H
#define GARNET_CL_VK_H

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "garnet_cl_spv_pure.h"

#define GARNET_CL_MAX_DEVICES 8u
#define GARNET_CL_MAX_EXT_STR 1024u

typedef struct garnet_vk_dispatch {
    PFN_vkGetInstanceProcAddr get_instance_proc_addr;
    PFN_vkCreateInstance create_instance;
    PFN_vkDestroyInstance destroy_instance;
    PFN_vkEnumeratePhysicalDevices enumerate_physical_devices;
    PFN_vkGetPhysicalDeviceProperties get_physical_device_properties;
    PFN_vkGetPhysicalDeviceProperties2 get_physical_device_properties2;
    PFN_vkGetPhysicalDeviceFeatures get_physical_device_features;
    PFN_vkGetPhysicalDeviceFeatures2 get_physical_device_features2;
    PFN_vkGetPhysicalDeviceMemoryProperties get_physical_device_memory_properties;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties get_physical_device_queue_family_properties;
    PFN_vkEnumerateDeviceExtensionProperties enumerate_device_extension_properties;
    PFN_vkCreateDevice create_device;
    PFN_vkGetDeviceProcAddr get_device_proc_addr;
} garnet_vk_dispatch;

typedef struct garnet_vk_dev_fns {
    PFN_vkDestroyDevice destroy_device;
    PFN_vkGetDeviceQueue get_device_queue;
    PFN_vkQueueSubmit queue_submit;
    PFN_vkQueueWaitIdle queue_wait_idle;
    PFN_vkDeviceWaitIdle device_wait_idle;
    PFN_vkCreateCommandPool create_command_pool;
    PFN_vkDestroyCommandPool destroy_command_pool;
    PFN_vkAllocateCommandBuffers allocate_command_buffers;
    PFN_vkFreeCommandBuffers free_command_buffers;
    PFN_vkBeginCommandBuffer begin_command_buffer;
    PFN_vkEndCommandBuffer end_command_buffer;
    PFN_vkCreateFence create_fence;
    PFN_vkDestroyFence destroy_fence;
    PFN_vkWaitForFences wait_for_fences;
    PFN_vkCreateBuffer create_buffer;
    PFN_vkDestroyBuffer destroy_buffer;
    PFN_vkGetBufferMemoryRequirements get_buffer_memory_requirements;
    PFN_vkBindBufferMemory bind_buffer_memory;
    PFN_vkCreateImage create_image;
    PFN_vkDestroyImage destroy_image;
    PFN_vkGetImageMemoryRequirements get_image_memory_requirements;
    PFN_vkBindImageMemory bind_image_memory;
    PFN_vkCreateImageView create_image_view;
    PFN_vkDestroyImageView destroy_image_view;
    PFN_vkCreateSampler create_sampler;
    PFN_vkDestroySampler destroy_sampler;
    PFN_vkAllocateMemory allocate_memory;
    PFN_vkFreeMemory free_memory;
    PFN_vkMapMemory map_memory;
    PFN_vkUnmapMemory unmap_memory;
    PFN_vkCreateShaderModule create_shader_module;
    PFN_vkDestroyShaderModule destroy_shader_module;
    PFN_vkCreateDescriptorSetLayout create_descriptor_set_layout;
    PFN_vkDestroyDescriptorSetLayout destroy_descriptor_set_layout;
    PFN_vkCreatePipelineLayout create_pipeline_layout;
    PFN_vkDestroyPipelineLayout destroy_pipeline_layout;
    PFN_vkCreateDescriptorPool create_descriptor_pool;
    PFN_vkDestroyDescriptorPool destroy_descriptor_pool;
    PFN_vkAllocateDescriptorSets allocate_descriptor_sets;
    PFN_vkFreeDescriptorSets free_descriptor_sets;
    PFN_vkUpdateDescriptorSets update_descriptor_sets;
    PFN_vkCreateComputePipelines create_compute_pipelines;
    PFN_vkDestroyPipeline destroy_pipeline;
    PFN_vkCreateQueryPool create_query_pool;
    PFN_vkDestroyQueryPool destroy_query_pool;
    PFN_vkGetQueryPoolResults get_query_pool_results;
    PFN_vkCmdBindPipeline cmd_bind_pipeline;
    PFN_vkCmdBindDescriptorSets cmd_bind_descriptor_sets;
    PFN_vkCmdPushConstants cmd_push_constants;
    PFN_vkCmdDispatch cmd_dispatch;
    PFN_vkCmdCopyBuffer cmd_copy_buffer;
    PFN_vkCmdFillBuffer cmd_fill_buffer;
    PFN_vkCmdCopyBufferToImage cmd_copy_buffer_to_image;
    PFN_vkCmdCopyImageToBuffer cmd_copy_image_to_buffer;
    PFN_vkCmdCopyImage cmd_copy_image;
    PFN_vkCmdPipelineBarrier cmd_pipeline_barrier;
    PFN_vkCmdResetQueryPool cmd_reset_query_pool;
    PFN_vkCmdWriteTimestamp cmd_write_timestamp;
} garnet_vk_dev_fns;

typedef struct garnet_vk_buffer {
    VkBuffer buffer;
    VkDeviceMemory memory;
    uint64_t size;
    void *mapped_ptr;
    bool host_visible;
    bool host_cached;
} garnet_vk_buffer;

typedef struct garnet_vk_device {
    VkPhysicalDevice physical;
    VkDevice device;
    VkQueue compute_queue;
    VkCommandPool command_pool;
    VkDescriptorPool descriptor_pool;
    garnet_vk_buffer null_buffer; /* bound for a buffer argument set to NULL */
    pthread_mutex_t queue_lock;
    garnet_vk_dev_fns fn;

    uint32_t compute_family;
    uint32_t timestamp_valid_bits;
    float timestamp_period_ns;

    char device_name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
    char vendor_name[64];
    char driver_version[128];
    char extensions_str[GARNET_CL_MAX_EXT_STR];
    uint32_t vendor_id;
    uint32_t api_version;
    uint32_t compute_units;
    uint32_t max_clock_mhz;
    uint32_t subgroup_size;
    uint32_t max_work_group_size;
    uint32_t max_work_item_sizes[3];
    uint32_t max_work_group_count[3]; /* per vkCmdDispatch */
    uint32_t max_push_constant_size;
    uint64_t global_mem_size;
    uint64_t max_mem_alloc_size;
    uint64_t local_mem_size;
    uint64_t max_constant_buf_size;
    uint32_t mem_base_addr_align_bits;
    uint32_t max_image2d_dim;
    uint32_t max_image3d_dim;
    uint32_t max_image_array_layers;
    bool unified_memory;
    bool has_fp16;
    bool has_fp64;
    bool has_int64;
    bool has_int64_atomics;
    bool has_subgroups;
    /* SPIR-V capabilities a module may declare: what the enabled features and properties cover */
    uint32_t spirv_caps[64];
    uint32_t spirv_cap_count;

    VkPhysicalDeviceMemoryProperties mem_props;
} garnet_vk_device;

typedef struct garnet_vk_instance {
    void *icd_handle;
    VkInstance instance;
    garnet_vk_dispatch disp;
    uint32_t device_count;
    garnet_vk_device devices[GARNET_CL_MAX_DEVICES];
    bool initialized;
} garnet_vk_instance;

typedef struct garnet_vk_image {
    VkImage image;
    VkImageView view;
    VkDeviceMemory memory;
    VkFormat format;
    VkImageType image_type;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t array_layers;
    bool is_array; /* origin[2] and region[2] of a copy count layers */
    uint32_t element_size;
} garnet_vk_image;

typedef struct garnet_vk_desc_binding {
    uint32_t set; /* below the set_count of the dispatch */
    uint32_t binding;
    VkDescriptorType type;
    VkBuffer buffer;
    VkDeviceSize offset;
    VkDeviceSize range;
    VkImageView image_view;
    VkSampler sampler;
} garnet_vk_desc_binding;

typedef struct garnet_vk_dispatch_timestamps {
    bool valid;
    uint64_t start_ns;
    uint64_t end_ns;
} garnet_vk_dispatch_timestamps;

bool garnet_vk_init(garnet_vk_instance *vk);
void garnet_vk_shutdown(garnet_vk_instance *vk);

bool garnet_vk_buffer_create(garnet_vk_device *dev, uint64_t size, bool host_visible, garnet_vk_buffer *out);
void garnet_vk_buffer_destroy(garnet_vk_device *dev, garnet_vk_buffer *buf);
bool garnet_vk_buffer_read(garnet_vk_device *dev, garnet_vk_buffer *buf, uint64_t offset, uint64_t size, void *dst,
                           bool profile, garnet_vk_dispatch_timestamps *ts);
bool garnet_vk_buffer_write(garnet_vk_device *dev, garnet_vk_buffer *buf, uint64_t offset, uint64_t size,
                            const void *src, bool profile, garnet_vk_dispatch_timestamps *ts);
bool garnet_vk_buffer_copy(garnet_vk_device *dev, garnet_vk_buffer *src, uint64_t src_off, garnet_vk_buffer *dst,
                           uint64_t dst_off, uint64_t size, bool profile, garnet_vk_dispatch_timestamps *ts);
bool garnet_vk_buffer_fill(garnet_vk_device *dev, garnet_vk_buffer *dst, uint64_t offset, uint64_t size,
                           const void *pattern, size_t pattern_size, bool profile, garnet_vk_dispatch_timestamps *ts);

bool garnet_vk_image_create(garnet_vk_device *dev, VkImageType type, VkFormat format, uint32_t width, uint32_t height,
                            uint32_t depth, uint32_t layers, bool is_array, uint32_t elem_size, garnet_vk_image *out);
void garnet_vk_image_destroy(garnet_vk_device *dev, garnet_vk_image *img);
bool garnet_vk_image_transfer(garnet_vk_device *dev, garnet_vk_image *img, const size_t origin[3],
                              const size_t region[3], size_t row_pitch, size_t slice_pitch, void *host_ptr,
                              bool is_write, bool profile, garnet_vk_dispatch_timestamps *ts);
/* Tightly packed; offset is a multiple of the texel size. */
bool garnet_vk_image_buffer_copy(garnet_vk_device *dev, garnet_vk_image *img, const size_t origin[3],
                                 const size_t region[3], garnet_vk_buffer *buf, uint64_t offset, bool to_image,
                                 bool profile, garnet_vk_dispatch_timestamps *ts);
bool garnet_vk_image_copy(garnet_vk_device *dev, garnet_vk_image *src, const size_t src_origin[3],
                          garnet_vk_image *dst, const size_t dst_origin[3], const size_t region[3], bool profile,
                          garnet_vk_dispatch_timestamps *ts);

typedef struct garnet_vk_ndrange {
    uint32_t groups[3]; /* of the whole range; recorded in parts if above the device limit */
    size_t local[3];
    size_t offset[3]; /* global_work_offset; clspv expects it inside the region offset */
    const garnet_spv_ndrange *layout; /* where the part offsets go in the push constants */
} garnet_vk_ndrange;

bool garnet_vk_compute_dispatch(garnet_vk_device *dev, VkPipeline pipeline, VkPipelineLayout pipeline_layout,
                                const VkDescriptorSetLayout *set_layouts, uint32_t set_count,
                                const garnet_vk_desc_binding *bindings, uint32_t binding_count, const void *push_data, uint32_t push_size,
                                const garnet_vk_ndrange *range, bool profile, garnet_vk_dispatch_timestamps *ts);

uint64_t garnet_cl_monotonic_ns(void);

#endif /* GARNET_CL_VK_H */
