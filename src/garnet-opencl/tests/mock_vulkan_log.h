#ifndef GARNET_MOCK_VULKAN_LOG_H
#define GARNET_MOCK_VULKAN_LOG_H

/* What the mock Vulkan ICD saw for each vkCmdDispatch it executed. */

#include <stdint.h>

#define GARNET_MOCK_MAX_DISPATCHES 64u
#define GARNET_MOCK_MAX_SPEC 16u

typedef struct garnet_mock_dispatch {
    char entry[32];
    uint32_t groups[3];
    uint32_t spec_count;
    uint32_t spec_id[GARNET_MOCK_MAX_SPEC];
    uint32_t spec_value[GARNET_MOCK_MAX_SPEC];
    uint32_t push_size;
    uint8_t push[256];
    uint64_t binding0_range; /* 0 when no buffer is bound at binding 0 */
} garnet_mock_dispatch;

typedef const garnet_mock_dispatch *(*garnet_mock_get_dispatches_fn)(uint32_t *count);
typedef void (*garnet_mock_reset_dispatches_fn)(void);

#endif
