#ifndef GARNET_MOCK_VULKAN_LOG_H
#define GARNET_MOCK_VULKAN_LOG_H

/* What the mock Vulkan ICD saw for each vkCmdDispatch it executed. */

#include <stdint.h>

#define GARNET_MOCK_MAX_DISPATCHES 64u
#define GARNET_MOCK_MAX_SPEC 16u
#define GARNET_MOCK_MAX_SETS 4u
#define GARNET_MOCK_MAX_DESCRIPTORS 8u

/* How a bound VkSampler was created: linear filter, VkSamplerAddressMode, unnormalized coordinates. */
#define GARNET_MOCK_SAMPLER(linear, address, unnormalized) \
    ((uint32_t)(linear) | (uint32_t)(address) << 4u | (uint32_t)(unnormalized) << 8u)
typedef int (*garnet_mock_live_samplers_fn)(void);
typedef int (*garnet_mock_last_view_type_fn)(void); /* VkImageViewType */

typedef struct garnet_mock_descriptor {
    uint32_t set;
    uint32_t binding;
    uint32_t type; /* VkDescriptorType */
    uint64_t range;
    uint8_t head[32]; /* the first bytes of a bound buffer */
    uint32_t sampler; /* GARNET_MOCK_SAMPLER() of a bound sampler */
} garnet_mock_descriptor;

typedef struct garnet_mock_dispatch {
    char entry[32];
    uint32_t groups[3];
    uint32_t spec_count;
    uint32_t spec_id[GARNET_MOCK_MAX_SPEC];
    uint32_t spec_value[GARNET_MOCK_MAX_SPEC];
    uint32_t push_size;
    uint8_t push[256];
    uint64_t binding0_range; /* 0 when no buffer is bound at set 0, binding 0 */
    uint32_t descriptor_count;
    garnet_mock_descriptor descriptors[GARNET_MOCK_MAX_DESCRIPTORS];
} garnet_mock_dispatch;

typedef const garnet_mock_dispatch *(*garnet_mock_get_dispatches_fn)(uint32_t *count);
typedef void (*garnet_mock_reset_dispatches_fn)(void);
typedef uint32_t (*garnet_mock_buffer_copies_fn)(void);

/* Device features the last vkCreateDevice asked for, one bit each. */
enum {
    GARNET_MOCK_FEATURE_INT8 = 1u << 0,
    GARNET_MOCK_FEATURE_INT16 = 1u << 1,
    GARNET_MOCK_FEATURE_STORAGE8 = 1u << 2,
    GARNET_MOCK_FEATURE_STORAGE16 = 1u << 3,
    GARNET_MOCK_FEATURE_VARIABLE_POINTERS = 1u << 4,
    GARNET_MOCK_FEATURE_MEMORY_MODEL = 1u << 5,
    GARNET_MOCK_FEATURE_IMAGE_WITHOUT_FORMAT = 1u << 6
};
typedef uint32_t (*garnet_mock_enabled_features_fn)(void);

#endif
