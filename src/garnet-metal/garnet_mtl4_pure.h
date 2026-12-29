#ifndef GARNET_MTL4_PURE_H
#define GARNET_MTL4_PURE_H

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan_core.h>

#include "garnet_async_compute.h"

enum { RDNA4MTL4_MAX_SEGMENTS = 8 };

typedef enum {
    RDNA4MTL4_FAM_GFX = 0,
    RDNA4MTL4_FAM_COMPUTE = 1,
} rdna4mtl4_family;

typedef struct {
    VkCommandBuffer command;
    VkCommandBuffer linear_init;
    rdna4mtl4_family family;
} rdna4mtl4_segment;

typedef struct {
    uint64_t generation;
    uint32_t busy;
} rdna4mtl4_allocator;

typedef enum {
    RDNA4MTL4_IDLE,
    RDNA4MTL4_RECORDING,
    RDNA4MTL4_EXECUTABLE,
    RDNA4MTL4_PENDING,
} rdna4mtl4_command_state;

typedef struct {
    rdna4mtl4_allocator *allocator;
    uint64_t generation;
    rdna4mtl4_command_state state;
    uint32_t segment_count;
    rdna4mtl4_segment segments[RDNA4MTL4_MAX_SEGMENTS];
} rdna4mtl4_command;

static inline rdna4mtl4_family rdna4mtl4_encoder_family(
    int isWs, int asyncOn, int isRender,
    int needsGfxOnlyOp, int argPrep, int icbOrRt, int incompatTex) {
    if (isWs || !asyncOn || isRender || needsGfxOnlyOp)
        return RDNA4MTL4_FAM_GFX;
    if (garnet_async_compute_needs_gfx_fallback(1, argPrep ? 1 : 0, icbOrRt ? 1 : 0, incompatTex ? 1 : 0))
        return RDNA4MTL4_FAM_GFX;
    return RDNA4MTL4_FAM_COMPUTE;
}

// Reserve the final segment slot when switching to compute so a later graphics encoder can always open GFX.
static inline int rdna4mtl4_segment_next(rdna4mtl4_family cur, rdna4mtl4_family want,
                                         uint32_t nseg, uint32_t cap,
                                         uint32_t *outNseg) {
    if (!cap) {
        if (outNseg) *outNseg = nseg;
        return 0;
    }
    if (!nseg) {
        if (outNseg) *outNseg = 1u;
        return 1;
    }
    if (cur == want || nseg >= cap) {
        if (outNseg) *outNseg = nseg;
        return 0;
    }
    if (want == RDNA4MTL4_FAM_COMPUTE && nseg + 1u >= cap) {
        if (outNseg) *outNseg = nseg;
        return 0;
    }
    if (outNseg) *outNseg = nseg + 1u;
    return 1;
}

static inline bool rdna4mtl4_allocator_reset(rdna4mtl4_allocator *allocator) {
    if (allocator->busy || allocator->generation == UINT64_MAX) return false;
    ++allocator->generation;
    return true;
}

static inline bool rdna4mtl4_command_begin(rdna4mtl4_command *command, rdna4mtl4_allocator *allocator) {
    if (allocator->busy == UINT32_MAX || (command->state != RDNA4MTL4_IDLE &&
        (command->state != RDNA4MTL4_EXECUTABLE || command->generation == command->allocator->generation)))
        return false;
    ++allocator->busy;
    *command = (rdna4mtl4_command){
        .allocator = allocator,
        .generation = allocator->generation,
        .state = RDNA4MTL4_RECORDING,
    };
    return true;
}

static inline bool rdna4mtl4_command_end(rdna4mtl4_command *command) {
    if (command->state != RDNA4MTL4_RECORDING) return false;
    --command->allocator->busy;
    command->state = RDNA4MTL4_EXECUTABLE;
    return true;
}

static inline bool rdna4mtl4_command_submit(rdna4mtl4_command *command) {
    if (command->state != RDNA4MTL4_EXECUTABLE || command->generation != command->allocator->generation ||
        command->allocator->busy == UINT32_MAX)
        return false;
    ++command->allocator->busy;
    command->state = RDNA4MTL4_PENDING;
    return true;
}

static inline bool rdna4mtl4_command_discard(rdna4mtl4_command *command) {
    if (command->state == RDNA4MTL4_PENDING) return false;
    if (command->state == RDNA4MTL4_RECORDING) --command->allocator->busy;
    *command = (rdna4mtl4_command){0};
    return true;
}

static inline bool rdna4mtl4_command_retire(rdna4mtl4_command *command) {
    if (command->state != RDNA4MTL4_PENDING) return false;
    --command->allocator->busy;
    *command = (rdna4mtl4_command){0};
    return true;
}

// Hand a pending command to the submission that will retire it. The command buffer object is idle
// again, so the next frame can record it with another allocator while this one is on the GPU. The
// allocator stays busy until the submission retires.
static inline bool rdna4mtl4_command_detach(rdna4mtl4_command *command, rdna4mtl4_command *submission) {
    if (command->state != RDNA4MTL4_PENDING || submission->state != RDNA4MTL4_IDLE) return false;
    *submission = *command;
    *command = (rdna4mtl4_command){0};
    return true;
}

typedef struct {
    VkDeviceAddress address;
    VkDeviceSize length;
    VkBuffer buffer;
} rdna4mtl4_bda_entry;

typedef struct {
    rdna4mtl4_bda_entry *entries;
    size_t count, capacity;
} garnet_bda_map_t;

static inline size_t rdna4mtl4_bda_lower_bound(const garnet_bda_map_t *map, VkDeviceAddress address) {
    size_t first = 0, end = map->count;
    while (first < end) {
        size_t middle = first + (end - first) / 2;
        if (map->entries[middle].address < address) first = middle + 1;
        else end = middle;
    }
    return first;
}

static inline bool rdna4mtl4_bda_insert(garnet_bda_map_t *map, VkDeviceAddress address,
                                        VkDeviceSize length, VkBuffer buffer) {
    if (!address || !length || !buffer || length - 1 > UINT64_MAX - address || map->count == map->capacity)
        return false;
    size_t slot = rdna4mtl4_bda_lower_bound(map, address);
    rdna4mtl4_bda_entry *entries = map->entries;
    if ((slot < map->count && length > entries[slot].address - address) ||
        (slot && entries[slot - 1].length > address - entries[slot - 1].address))
        return false;
    memmove(entries + slot + 1, entries + slot, (map->count - slot) * sizeof(*entries));
    entries[slot] = (rdna4mtl4_bda_entry){address, length, buffer};
    ++map->count;
    return true;
}

static inline bool rdna4mtl4_bda_remove(garnet_bda_map_t *map, VkDeviceAddress address, VkBuffer buffer) {
    size_t slot = rdna4mtl4_bda_lower_bound(map, address);
    rdna4mtl4_bda_entry *entries = map->entries;
    if (slot == map->count || entries[slot].address != address || entries[slot].buffer != buffer) return false;
    --map->count;
    memmove(entries + slot, entries + slot + 1, (map->count - slot) * sizeof(*entries));
    return true;
}

static inline bool rdna4mtl4_bda_lookup(const garnet_bda_map_t *map, VkDeviceAddress address,
                                       VkDeviceSize length, VkBuffer *buffer, VkDeviceSize *offset) {
    if (!length) return false;
    size_t slot = rdna4mtl4_bda_lower_bound(map, address);
    if (slot == map->count || map->entries[slot].address != address) {
        if (!slot) return false;
        --slot;
    }
    const rdna4mtl4_bda_entry *entry = &map->entries[slot];
    VkDeviceSize relative = address - entry->address;
    if (relative >= entry->length || length > entry->length - relative) return false;
    *buffer = entry->buffer;
    *offset = relative;
    return true;
}

enum {
    RDNA4MTL4_STAGE_VERTEX = 1u << 0,
    RDNA4MTL4_STAGE_FRAGMENT = 1u << 1,
    RDNA4MTL4_STAGE_OBJECT = 1u << 3,
    RDNA4MTL4_STAGE_MESH = 1u << 4,
    RDNA4MTL4_STAGE_RESOURCE_STATE = 1u << 26,
    RDNA4MTL4_STAGE_DISPATCH = 1u << 27,
    RDNA4MTL4_STAGE_BLIT = 1u << 28,
    RDNA4MTL4_STAGE_ACCELERATION_STRUCTURE = 1u << 29,
    RDNA4MTL4_STAGE_MACHINE_LEARNING = 1u << 30,
    RDNA4MTL4_VISIBILITY_DEVICE = 1u << 0,
    RDNA4MTL4_VISIBILITY_RESOURCE_ALIAS = 1u << 1,
};

static inline VkPipelineStageFlags2 rdna4mtl4_stage_mask(uint64_t stages, VkPipelineStageFlags2 enabled_optional) {
    if (stages == INT64_MAX) return VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    static const struct {
        uint32_t metal;
        VkPipelineStageFlags2 vulkan, requires;
    } mapping[] = {
        {RDNA4MTL4_STAGE_VERTEX, VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
            VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, 0},
        {RDNA4MTL4_STAGE_FRAGMENT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
            VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0},
        {RDNA4MTL4_STAGE_OBJECT, VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
            VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT},
        {RDNA4MTL4_STAGE_MESH, VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
            VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT},
        {RDNA4MTL4_STAGE_RESOURCE_STATE, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0},
        {RDNA4MTL4_STAGE_DISPATCH, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, 0},
        {RDNA4MTL4_STAGE_BLIT, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, 0},
        {RDNA4MTL4_STAGE_ACCELERATION_STRUCTURE, VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
            VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR},
        {RDNA4MTL4_STAGE_MACHINE_LEARNING, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, 0},
    };
    VkPipelineStageFlags2 mask = 0;
    for (size_t index = 0; index < sizeof(mapping) / sizeof(mapping[0]); ++index) {
        if ((stages & mapping[index].metal) && (enabled_optional & mapping[index].requires) == mapping[index].requires) {
            mask |= mapping[index].vulkan;
            stages &= ~(uint64_t)mapping[index].metal;
        }
    }
    return stages ? 0 : mask;
}

static inline bool rdna4mtl4_barrier(uint64_t after, uint64_t before, uint64_t visibility,
                                    VkPipelineStageFlags2 enabled_optional, VkMemoryBarrier2 *out) {
    const uint64_t valid_visibility = RDNA4MTL4_VISIBILITY_DEVICE | RDNA4MTL4_VISIBILITY_RESOURCE_ALIAS;
    if (visibility & ~valid_visibility) return false;
    const VkPipelineStageFlags2 source = rdna4mtl4_stage_mask(after, enabled_optional);
    const VkPipelineStageFlags2 destination = rdna4mtl4_stage_mask(before, enabled_optional);
    if (!source || !destination) return false;
    if (after == RDNA4MTL4_STAGE_DISPATCH && before == RDNA4MTL4_STAGE_DISPATCH &&
        visibility == RDNA4MTL4_VISIBILITY_DEVICE) {
        *out = (VkMemoryBarrier2){
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
            .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
                VK_ACCESS_2_UNIFORM_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT |
                VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT,
        };
        return true;
    }
    *out = (VkMemoryBarrier2){
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = source, .dstStageMask = destination,
        .srcAccessMask = visibility ? VK_ACCESS_2_MEMORY_WRITE_BIT : 0,
        .dstAccessMask = visibility ? VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT : 0,
    };
    return true;
}

enum {
    RDNA4MTL4_MAX_BUFFERS = 31,
    RDNA4MTL4_MAX_TEXTURES = 128,
    RDNA4MTL4_MAX_SAMPLERS = 16,
};

typedef enum {
    RDNA4MTL4_UNSET,
    RDNA4MTL4_NIL,
    RDNA4MTL4_ADDRESS,
    RDNA4MTL4_ADDRESS_STRIDED,
    RDNA4MTL4_BUFFER_RESOURCE,
    RDNA4MTL4_TEXTURE,
    RDNA4MTL4_SAMPLER,
} rdna4mtl4_binding_kind;

typedef struct {
    rdna4mtl4_binding_kind kind;
    uint64_t value, stride;
} rdna4mtl4_binding;

typedef struct {
    uint32_t buffers, textures, samplers;
    bool initialize_nil, attribute_strides;
    uint64_t generation;
    rdna4mtl4_binding slots[RDNA4MTL4_MAX_BUFFERS + RDNA4MTL4_MAX_TEXTURES + RDNA4MTL4_MAX_SAMPLERS];
} rdna4mtl4_arguments;

static inline bool rdna4mtl4_arguments_init(rdna4mtl4_arguments *table, uint64_t buffers, uint64_t textures,
                                           uint64_t samplers, bool initialize_nil, bool attribute_strides) {
    if (buffers > RDNA4MTL4_MAX_BUFFERS || textures > RDNA4MTL4_MAX_TEXTURES || samplers > RDNA4MTL4_MAX_SAMPLERS)
        return false;
    *table = (rdna4mtl4_arguments){.buffers = (uint32_t)buffers, .textures = (uint32_t)textures,
        .samplers = (uint32_t)samplers, .initialize_nil = initialize_nil,
        .attribute_strides = attribute_strides, .generation = 1};
    return true;
}

static inline int rdna4mtl4_argument_slot(const rdna4mtl4_arguments *table, rdna4mtl4_binding_kind kind, uint64_t index) {
    switch (kind) {
    case RDNA4MTL4_ADDRESS:
    case RDNA4MTL4_ADDRESS_STRIDED:
    case RDNA4MTL4_BUFFER_RESOURCE:
        return index < table->buffers ? (int)index : -1;
    case RDNA4MTL4_TEXTURE:
        return index < table->textures ? (int)(table->buffers + index) : -1;
    case RDNA4MTL4_SAMPLER:
        return index < table->samplers ? (int)(table->buffers + table->textures + index) : -1;
    default:
        return -1;
    }
}

static inline bool rdna4mtl4_argument_write(rdna4mtl4_arguments *table, uint64_t index, rdna4mtl4_binding binding) {
    const int slot = rdna4mtl4_argument_slot(table, binding.kind, index);
    if (slot < 0 || (binding.kind == RDNA4MTL4_ADDRESS_STRIDED && !table->attribute_strides)) return false;
    if (binding.kind != RDNA4MTL4_ADDRESS_STRIDED) binding.stride = 0;
    table->slots[slot] = binding.value ? binding : (rdna4mtl4_binding){.kind = RDNA4MTL4_NIL};
    if (!++table->generation) ++table->generation;
    return true;
}

static inline bool rdna4mtl4_argument_read(const rdna4mtl4_arguments *table, rdna4mtl4_binding_kind kind, uint64_t index,
                                          rdna4mtl4_binding *binding) {
    const int slot = rdna4mtl4_argument_slot(table, kind, index);
    if (slot < 0) return false;
    *binding = table->slots[slot];
    if (table->initialize_nil && binding->kind == RDNA4MTL4_UNSET) binding->kind = RDNA4MTL4_NIL;
    return true;
}

typedef enum {
    RDNA4MTL4_FENCE_WAIT_ELIDE = 0,
    RDNA4MTL4_FENCE_WAIT_ENQUEUE = 1,
    RDNA4MTL4_FENCE_WAIT_FAIL = 2,
} rdna4mtl4_fence_wait_decision;

static inline rdna4mtl4_fence_wait_decision rdna4mtl4_fence_wait_action(
    int checkpoint_state, int pending_state, int failed_state,
    uint64_t producer_cb_id, uint64_t consumer_cb_id) {
    if (checkpoint_state == failed_state) return RDNA4MTL4_FENCE_WAIT_FAIL;
    if (checkpoint_state != pending_state) return RDNA4MTL4_FENCE_WAIT_ELIDE;
    if (producer_cb_id != 0ull && producer_cb_id == consumer_cb_id) return RDNA4MTL4_FENCE_WAIT_ELIDE;
    return RDNA4MTL4_FENCE_WAIT_ENQUEUE;
}

typedef struct {
    size_t wait_offset, wait_count;
    size_t update_offset, update_count;
} rdna4mtl4_fence_batch_item;

static inline bool rdna4mtl4_fence_batch_plan(
    const rdna4mtl4_fence_batch_item *items, size_t item_count,
    const uint64_t *waits, const uint64_t *updates,
    uint64_t *external_out, size_t external_capacity, size_t *external_count) {
    size_t total_external = 0;
    for (size_t i = 0; i < item_count; ++i) {
        for (size_t w = 0; w < items[i].wait_count; ++w) {
            const uint64_t token = waits[items[i].wait_offset + w];
            if (!token) return false;
            bool satisfied_earlier = false;
            for (size_t j = 0; j < i && !satisfied_earlier; ++j) {
                for (size_t u = 0; u < items[j].update_count; ++u) {
                    if (updates[items[j].update_offset + u] == token) {
                        satisfied_earlier = true;
                        break;
                    }
                }
            }
            if (satisfied_earlier) continue;
            for (size_t j = i; j < item_count; ++j) {
                for (size_t u = 0; u < items[j].update_count; ++u) {
                    if (updates[items[j].update_offset + u] == token) return false;
                }
            }
            bool duplicate = false;
            for (size_t k = 0; k < total_external; ++k) {
                if (external_out[k] == token) { duplicate = true; break; }
            }
            if (!duplicate) {
                if (total_external == external_capacity) return false;
                external_out[total_external++] = token;
            }
        }
    }
    *external_count = total_external;
    return true;
}

enum { RDNA4MTL4_MAX_SURFACE_INFLIGHT = 64 };

typedef struct {
    uint32_t surface_id;
    uint64_t seq;
} rdna4mtl4_surface_ref;

typedef struct {
    uint64_t next_seq;
    uint32_t count;
    uint32_t overflow_count;
    uint64_t overflow_seq;
    rdna4mtl4_surface_ref refs[RDNA4MTL4_MAX_SURFACE_INFLIGHT];
} rdna4mtl4_surface_tracker;

static inline uint64_t rdna4mtl4_surface_begin(rdna4mtl4_surface_tracker *tracker,
                                               const uint32_t *surface_ids, size_t count,
                                               bool *overflowed) {
    if (overflowed) *overflowed = false;
    if (!surface_ids || !count) return 0;
    bool has_any = false;
    for (size_t i = 0; i < count; ++i) {
        if (surface_ids[i]) { has_any = true; break; }
    }
    if (!has_any || tracker->next_seq == UINT64_MAX) return 0;
    const uint64_t seq = ++tracker->next_seq;
    bool ovf = false;
    for (size_t i = 0; i < count; ++i) {
        const uint32_t sid = surface_ids[i];
        if (!sid) continue;
        bool dup = false;
        for (size_t j = 0; j < i; ++j) {
            if (surface_ids[j] == sid) { dup = true; break; }
        }
        if (dup) continue;
        if (tracker->count < RDNA4MTL4_MAX_SURFACE_INFLIGHT) {
            tracker->refs[tracker->count++] = (rdna4mtl4_surface_ref){sid, seq};
        } else {
            ovf = true;
        }
    }
    if (ovf) {
        ++tracker->overflow_count;
        tracker->overflow_seq = seq;
        if (overflowed) *overflowed = true;
    }
    return seq;
}

static inline void rdna4mtl4_surface_end(rdna4mtl4_surface_tracker *tracker,
                                         uint64_t seq, bool overflowed) {
    if (!seq) return;
    uint32_t out = 0;
    for (uint32_t i = 0; i < tracker->count; ++i) {
        if (tracker->refs[i].seq != seq) tracker->refs[out++] = tracker->refs[i];
    }
    tracker->count = out;
    if (overflowed && tracker->overflow_count) {
        if (--tracker->overflow_count == 0) tracker->overflow_seq = 0;
    }
}

static inline uint64_t rdna4mtl4_surface_wait_target(const rdna4mtl4_surface_tracker *tracker,
                                                     uint32_t surface_id) {
    if (!surface_id) return 0;
    uint64_t target = tracker->overflow_count ? tracker->overflow_seq : 0;
    for (uint32_t i = 0; i < tracker->count; ++i) {
        if (tracker->refs[i].surface_id == surface_id && tracker->refs[i].seq > target)
            target = tracker->refs[i].seq;
    }
    return target;
}

static inline bool rdna4mtl4_surface_is_done(const rdna4mtl4_surface_tracker *tracker,
                                             uint32_t surface_id, uint64_t target_seq) {
    if (!surface_id || !target_seq) return true;
    if (tracker->overflow_count && target_seq <= tracker->overflow_seq) return false;
    for (uint32_t i = 0; i < tracker->count; ++i) {
        if (tracker->refs[i].surface_id == surface_id && tracker->refs[i].seq <= target_seq)
            return false;
    }
    return true;
}

// ---- Suspending / Resuming multi-CB render pass chain validation ----

enum {
    RDNA4MTL4_RENDER_OPT_SUSPENDING = 1u << 0,
    RDNA4MTL4_RENDER_OPT_RESUMING   = 1u << 1,
    RDNA4MTL4_RENDER_OPT_VALID_MASK = RDNA4MTL4_RENDER_OPT_SUSPENDING | RDNA4MTL4_RENDER_OPT_RESUMING,
};

enum {
    RDNA4MTL4_LOAD_DONT_CARE = 0u,
    RDNA4MTL4_LOAD_LOAD      = 1u,
    RDNA4MTL4_LOAD_CLEAR     = 2u,
};

enum {
    RDNA4MTL4_STORE_DONT_CARE                  = 0u,
    RDNA4MTL4_STORE_STORE                      = 1u,
    RDNA4MTL4_STORE_MULTISAMPLE_RESOLVE        = 2u,
    RDNA4MTL4_STORE_STORE_AND_RESOLVE          = 3u,
    RDNA4MTL4_STORE_UNKNOWN                    = 4u,
};

static inline bool rdna4mtl4_render_options_valid(uint64_t options) {
    return (options & ~(uint64_t)RDNA4MTL4_RENDER_OPT_VALID_MASK) == 0u;
}

static inline uint64_t rdna4mtl4_render_load_action_adjust(uint64_t load_action, uint64_t options) {
    if ((options & RDNA4MTL4_RENDER_OPT_RESUMING) &&
        (load_action == RDNA4MTL4_LOAD_CLEAR || load_action == RDNA4MTL4_LOAD_DONT_CARE))
        return RDNA4MTL4_LOAD_LOAD;
    return load_action;
}

static inline uint64_t rdna4mtl4_render_store_action_adjust(uint64_t store_action, uint64_t options) {
    if ((options & RDNA4MTL4_RENDER_OPT_SUSPENDING) &&
        (store_action == RDNA4MTL4_STORE_DONT_CARE ||
         store_action == RDNA4MTL4_STORE_MULTISAMPLE_RESOLVE ||
         store_action == RDNA4MTL4_STORE_STORE_AND_RESOLVE))
        return RDNA4MTL4_STORE_STORE;
    return store_action;
}

typedef struct {
    uint32_t encoder_count;
    uint32_t first_options;
    uint32_t last_options;
    uint64_t first_pass_sig;
    uint64_t last_pass_sig;
    bool has_non_render;
    bool invalid;
} rdna4mtl4_render_chain_entry;

static inline bool rdna4mtl4_render_chain_record_encoder(rdna4mtl4_render_chain_entry *entry,
                                                         bool is_render, uint64_t options,
                                                         uint64_t pass_sig) {
    if (!entry) return false;
    if (!is_render) {
        if (entry->encoder_count > 0 && (entry->last_options & RDNA4MTL4_RENDER_OPT_SUSPENDING)) {
            entry->invalid = true;
            return false;
        }
        entry->has_non_render = true;
        ++entry->encoder_count;
        entry->last_options = 0u;
        entry->last_pass_sig = 0u;
        return true;
    }
    if (!rdna4mtl4_render_options_valid(options)) {
        entry->invalid = true;
        return false;
    }
    const bool resuming = (options & RDNA4MTL4_RENDER_OPT_RESUMING) != 0u;
    const bool suspending = (options & RDNA4MTL4_RENDER_OPT_SUSPENDING) != 0u;
    // A Resuming render pass must be the very first encoder in its command buffer.
    if (resuming && entry->encoder_count > 0) {
        entry->invalid = true;
        return false;
    }
    // No encoder may follow a Suspending render pass inside the same command buffer.
    if (entry->encoder_count > 0 && (entry->last_options & RDNA4MTL4_RENDER_OPT_SUSPENDING)) {
        entry->invalid = true;
        return false;
    }
    // Metal 4 forbids mixing a Resuming-only pass and a later Suspending-only pass in one CB
    // (a middle pass uses Suspending | Resuming on a single encoder).
    if (suspending && !resuming && (entry->first_options & RDNA4MTL4_RENDER_OPT_RESUMING)) {
        entry->invalid = true;
        return false;
    }
    if (entry->encoder_count == 0) {
        entry->first_options = (uint32_t)options;
        entry->first_pass_sig = pass_sig;
    }
    entry->last_options = (uint32_t)options;
    entry->last_pass_sig = pass_sig;
    ++entry->encoder_count;
    return true;
}

static inline bool rdna4mtl4_render_chain_validate_batch(const rdna4mtl4_render_chain_entry *entries,
                                                         size_t count) {
    bool open_pass = false;
    uint64_t open_sig = 0u;
    for (size_t i = 0; i < count; ++i) {
        const rdna4mtl4_render_chain_entry *e = &entries[i];
        if (e->invalid) return false;
        const bool starts_resuming = e->encoder_count > 0 &&
            (e->first_options & RDNA4MTL4_RENDER_OPT_RESUMING) != 0u;
        const bool ends_suspending = e->encoder_count > 0 &&
            (e->last_options & RDNA4MTL4_RENDER_OPT_SUSPENDING) != 0u;
        if (open_pass) {
            // While suspended, the next CB MUST resume the exact same render pass without
            // intervening empty or non-render CBs.
            if (!starts_resuming || e->first_pass_sig != open_sig) return false;
            if (e->encoder_count == 1 && ends_suspending) {
                // Middle CB: Suspending | Resuming continues the suspended pass.
                if (e->last_pass_sig != open_sig) return false;
                continue;
            }
            // Resumed pass closes here (possibly opening a new Suspending pass later if valid).
            open_pass = ends_suspending;
            open_sig = ends_suspending ? e->last_pass_sig : 0u;
        } else {
            if (starts_resuming) return false;
            if (ends_suspending) {
                open_pass = true;
                open_sig = e->last_pass_sig;
            }
        }
    }
    return !open_pass;
}

// ---- Indirect thread dispatch helper (MTLDispatchThreadsIndirectArguments) ----

typedef struct {
    uint32_t threads_per_grid[3];
    uint32_t threads_per_threadgroup[3];
} rdna4mtl4_dispatch_threads_indirect_args;

_Static_assert(sizeof(rdna4mtl4_dispatch_threads_indirect_args) == 24u,
               "MTLDispatchThreadsIndirectArguments size");

static inline bool rdna4mtl4_indirect_threads_to_groups(
    const rdna4mtl4_dispatch_threads_indirect_args *args, uint32_t out_groups[3]) {
    if (!args || !out_groups) return false;
    for (int i = 0; i < 3; ++i) {
        const uint32_t g = args->threads_per_grid[i];
        const uint32_t l = args->threads_per_threadgroup[i];
        if (l == 0u) return false;
        if (g == 0u) {
            out_groups[i] = 0u;
        } else {
            const uint64_t groups = ((uint64_t)g + (uint64_t)l - 1u) / (uint64_t)l;
            if (groups > UINT32_MAX) return false;
            out_groups[i] = (uint32_t)groups;
        }
    }
    return true;
}

// ---- Placement-sparse queue mapping helpers (64 KiB native PRT / 256 KiB = 4x64 KiB) ----

enum {
    RDNA4MTL4_SPARSE_TILE_BYTES        = 65536u,
    RDNA4MTL4_SPARSE_MODE_MAP          = 0u,
    RDNA4MTL4_SPARSE_MODE_UNMAP        = 1u,
    RDNA4MTL4_SPARSE_PAGE_DEFAULT      = 0,
    RDNA4MTL4_SPARSE_PAGE_16           = 101,
    RDNA4MTL4_SPARSE_PAGE_64           = 102,
    RDNA4MTL4_SPARSE_PAGE_256          = 103,
    RDNA4MTL4_SPARSE_BUF_MAX_PAGES     = 1048576u, // 64 GiB @ 64 KiB
};

static inline uint32_t rdna4mtl4_sparse_page_multiplier(int64_t sparse_page_size) {
    switch (sparse_page_size) {
    case RDNA4MTL4_SPARSE_PAGE_DEFAULT:
    case RDNA4MTL4_SPARSE_PAGE_64:
        return 1u;
    case RDNA4MTL4_SPARSE_PAGE_256:
        return 4u;
    case RDNA4MTL4_SPARSE_PAGE_16:
    default:
        return 0u; // 16 KiB and unknown page sizes cleanly rejected on GFX12 PRT
    }
}

static inline bool rdna4mtl4_sparse_tex_op_validate(uint32_t mode, uint64_t tile_count,
                                                    uint64_t heap_offset_tiles,
                                                    uint64_t heap_total_tiles,
                                                    bool has_heap, uint32_t page_mult) {
    if (mode != RDNA4MTL4_SPARSE_MODE_MAP && mode != RDNA4MTL4_SPARSE_MODE_UNMAP) return false;
    if (!page_mult) return false;
    if (tile_count == 0u) return true;
    if (mode == RDNA4MTL4_SPARSE_MODE_UNMAP) return true;
    if (!has_heap) return false;
    if (heap_offset_tiles > UINT64_MAX / page_mult || tile_count > UINT64_MAX / page_mult) return false;
    const uint64_t start_p = heap_offset_tiles * page_mult;
    const uint64_t count_p = tile_count * page_mult;
    if (start_p > heap_total_tiles || count_p > heap_total_tiles - start_p) return false;
    return true;
}

typedef struct {
    uint64_t mem_handle;
    uint64_t mem_offset;
    uint32_t heap_tag;
    uint32_t mapped;
} rdna4mtl4_sparse_buf_binding;

typedef struct {
    uint64_t page_count;      // total 64 KiB physical pages in buffer
    uint32_t page_mult;       // 1 for 64 KiB, 4 for 256 KiB logical tiles
    uint64_t mapped_pages;
    rdna4mtl4_sparse_buf_binding *pages;
} rdna4mtl4_sparse_buf_state;

static inline bool rdna4mtl4_sparse_buf_init(rdna4mtl4_sparse_buf_state *state,
                                             uint64_t byte_length, int64_t sparse_page_size) {
    if (!state) return false;
    memset(state, 0, sizeof *state);
    const uint32_t mult = rdna4mtl4_sparse_page_multiplier(sparse_page_size);
    if (!mult || !byte_length) return false;
    const uint64_t tile_bytes = (uint64_t)RDNA4MTL4_SPARSE_TILE_BYTES * mult;
    if (byte_length > UINT64_MAX - (tile_bytes - 1u)) return false;
    const uint64_t logical_tiles = (byte_length + tile_bytes - 1u) / tile_bytes;
    if (!logical_tiles || logical_tiles > RDNA4MTL4_SPARSE_BUF_MAX_PAGES / mult) return false;
    const uint64_t pages = logical_tiles * mult;
    state->pages = (rdna4mtl4_sparse_buf_binding *)calloc((size_t)pages, sizeof(*state->pages));
    if (!state->pages) return false;
    state->page_count = pages;
    state->page_mult = mult;
    return true;
}

static inline void rdna4mtl4_sparse_buf_destroy(rdna4mtl4_sparse_buf_state *state) {
    if (!state) return;
    free(state->pages);
    memset(state, 0, sizeof *state);
}

static inline bool rdna4mtl4_sparse_buf_validate_update(const rdna4mtl4_sparse_buf_state *state,
                                                        uint32_t mode, uint64_t tile_loc,
                                                        uint64_t tile_len, uint64_t heap_offset_tiles,
                                                        uint64_t heap_total_64k_pages, bool has_heap) {
    if (!state || !state->pages || !state->page_mult) return false;
    if (mode != RDNA4MTL4_SPARSE_MODE_MAP && mode != RDNA4MTL4_SPARSE_MODE_UNMAP) return false;
    const uint64_t total_logical = state->page_count / state->page_mult;
    if (tile_loc > total_logical || tile_len > total_logical - tile_loc) return false;
    return rdna4mtl4_sparse_tex_op_validate(mode, tile_len, heap_offset_tiles,
                                            heap_total_64k_pages, has_heap, state->page_mult);
}

static inline bool rdna4mtl4_sparse_buf_validate_copy(const rdna4mtl4_sparse_buf_state *src,
                                                      const rdna4mtl4_sparse_buf_state *dst,
                                                      uint64_t src_loc, uint64_t tile_len,
                                                      uint64_t dst_loc) {
    if (!src || !dst || !src->pages || !dst->pages || !src->page_mult || src->page_mult != dst->page_mult)
        return false;
    const uint64_t src_tiles = src->page_count / src->page_mult;
    const uint64_t dst_tiles = dst->page_count / dst->page_mult;
    if (src_loc > src_tiles || tile_len > src_tiles - src_loc) return false;
    if (dst_loc > dst_tiles || tile_len > dst_tiles - dst_loc) return false;
    return true;
}

typedef bool (*rdna4mtl4_sparse_buf_emit_fn)(const VkSparseMemoryBind *bind, void *ctx);

static inline bool rdna4mtl4_sparse_buf_emit_range(const rdna4mtl4_sparse_buf_state *state,
                                                   uint64_t first_page, uint64_t num_pages,
                                                   rdna4mtl4_sparse_buf_emit_fn emit, void *ctx) {
    if (!num_pages) return true;
    uint64_t run_start = first_page;
    while (run_start < first_page + num_pages) {
        const rdna4mtl4_sparse_buf_binding b0 = state->pages[run_start];
        uint64_t run_len = 1u;
        while (run_start + run_len < first_page + num_pages) {
            const rdna4mtl4_sparse_buf_binding bn = state->pages[run_start + run_len];
            if (bn.mapped != b0.mapped) break;
            if (b0.mapped && (bn.mem_handle != b0.mem_handle ||
                bn.mem_offset != b0.mem_offset + run_len * RDNA4MTL4_SPARSE_TILE_BYTES))
                break;
            ++run_len;
        }
        VkSparseMemoryBind vk = {
            .resourceOffset = run_start * RDNA4MTL4_SPARSE_TILE_BYTES,
            .size = run_len * RDNA4MTL4_SPARSE_TILE_BYTES,
            .memory = b0.mapped ? (VkDeviceMemory)(uintptr_t)b0.mem_handle : VK_NULL_HANDLE,
            .memoryOffset = b0.mapped ? b0.mem_offset : 0u,
            .flags = 0u,
        };
        if (!emit(&vk, ctx)) return false;
        run_start += run_len;
    }
    return true;
}

static inline bool rdna4mtl4_sparse_buf_apply_update(rdna4mtl4_sparse_buf_state *state,
                                                     uint32_t mode, uint64_t tile_loc,
                                                     uint64_t tile_len, uint64_t heap_offset_tiles,
                                                     uint64_t heap_total_64k_pages,
                                                     uint64_t mem_handle, uint64_t heap_base_offset,
                                                     uint32_t heap_tag,
                                                     rdna4mtl4_sparse_buf_emit_fn emit, void *ctx) {
    if (!rdna4mtl4_sparse_buf_validate_update(state, mode, tile_loc, tile_len, heap_offset_tiles,
                                              heap_total_64k_pages, mem_handle != 0u))
        return false;
    if (!tile_len) return true;
    const uint64_t first_page = tile_loc * state->page_mult;
    const uint64_t num_pages = tile_len * state->page_mult;
    const uint64_t heap_first = heap_offset_tiles * state->page_mult;
    for (uint64_t i = 0; i < num_pages; ++i) {
        rdna4mtl4_sparse_buf_binding *slot = &state->pages[first_page + i];
        if (mode == RDNA4MTL4_SPARSE_MODE_MAP) {
            if (!slot->mapped) ++state->mapped_pages;
            slot->mem_handle = mem_handle;
            slot->mem_offset = heap_base_offset + (heap_first + i) * RDNA4MTL4_SPARSE_TILE_BYTES;
            slot->heap_tag = heap_tag;
            slot->mapped = 1u;
        } else {
            if (slot->mapped && state->mapped_pages > 0u) --state->mapped_pages;
            *slot = (rdna4mtl4_sparse_buf_binding){0};
        }
    }
    return emit ? rdna4mtl4_sparse_buf_emit_range(state, first_page, num_pages, emit, ctx) : true;
}

static inline bool rdna4mtl4_sparse_buf_apply_copy(const rdna4mtl4_sparse_buf_state *src,
                                                   rdna4mtl4_sparse_buf_state *dst,
                                                   uint64_t src_loc, uint64_t tile_len,
                                                   uint64_t dst_loc,
                                                   rdna4mtl4_sparse_buf_emit_fn emit, void *ctx) {
    if (!rdna4mtl4_sparse_buf_validate_copy(src, dst, src_loc, tile_len, dst_loc)) return false;
    if (!tile_len) return true;
    const uint64_t src_first = src_loc * src->page_mult;
    const uint64_t dst_first = dst_loc * dst->page_mult;
    const uint64_t num_pages = tile_len * src->page_mult;
    rdna4mtl4_sparse_buf_binding *snap = (rdna4mtl4_sparse_buf_binding *)malloc((size_t)num_pages * sizeof(*snap));
    if (!snap) return false;
    memcpy(snap, src->pages + src_first, (size_t)num_pages * sizeof(*snap));
    for (uint64_t i = 0; i < num_pages; ++i) {
        const bool was_mapped = dst->pages[dst_first + i].mapped != 0u;
        const bool now_mapped = snap[i].mapped != 0u;
        if (!was_mapped && now_mapped) ++dst->mapped_pages;
        else if (was_mapped && !now_mapped && dst->mapped_pages > 0u) --dst->mapped_pages;
        dst->pages[dst_first + i] = snap[i];
    }
    free(snap);
    return emit ? rdna4mtl4_sparse_buf_emit_range(dst, dst_first, num_pages, emit, ctx) : true;
}

typedef struct {
    uint64_t first_page;
    uint64_t num_pages;
    uint64_t prev_mapped_pages;
    rdna4mtl4_sparse_buf_binding *saved;
} rdna4mtl4_sparse_buf_snapshot;

static inline bool rdna4mtl4_sparse_buf_snapshot_take(const rdna4mtl4_sparse_buf_state *state,
                                                      uint64_t tile_loc, uint64_t tile_len,
                                                      rdna4mtl4_sparse_buf_snapshot *out) {
    if (!state || !state->pages || !out) return false;
    memset(out, 0, sizeof *out);
    if (!tile_len) {
        out->prev_mapped_pages = state->mapped_pages;
        return true;
    }
    const uint64_t first = tile_loc * state->page_mult;
    const uint64_t num = tile_len * state->page_mult;
    if (first > state->page_count || num > state->page_count - first) return false;
    out->saved = (rdna4mtl4_sparse_buf_binding *)malloc((size_t)num * sizeof(*out->saved));
    if (!out->saved) return false;
    memcpy(out->saved, state->pages + first, (size_t)num * sizeof(*out->saved));
    out->first_page = first;
    out->num_pages = num;
    out->prev_mapped_pages = state->mapped_pages;
    return true;
}

static inline void rdna4mtl4_sparse_buf_snapshot_restore(rdna4mtl4_sparse_buf_state *state,
                                                         rdna4mtl4_sparse_buf_snapshot *snap) {
    if (!state || !snap) return;
    if (snap->saved && snap->num_pages && snap->first_page + snap->num_pages <= state->page_count)
        memcpy(state->pages + snap->first_page, snap->saved, (size_t)snap->num_pages * sizeof(*snap->saved));
    state->mapped_pages = snap->prev_mapped_pages;
}

static inline void rdna4mtl4_sparse_buf_snapshot_free(rdna4mtl4_sparse_buf_snapshot *snap) {
    if (!snap) return;
    free(snap->saved);
    memset(snap, 0, sizeof *snap);
}

// Per-tile placement-sparse binding map for sparse textures mapped against arbitrary heaps
// (and chained A -> B -> C copyTextureMappingsFromTexture:toTexture:).
typedef struct {
    uint64_t tile_count;
    uint64_t mapped_count;
    rdna4mtl4_sparse_buf_binding *tiles;
} rdna4mtl4_sparse_tex_placement;

static inline bool rdna4mtl4_sparse_tex_placement_init(rdna4mtl4_sparse_tex_placement *map, uint64_t tile_count) {
    if (!map) return false;
    memset(map, 0, sizeof *map);
    if (!tile_count) return true;
    map->tiles = (rdna4mtl4_sparse_buf_binding *)calloc((size_t)tile_count, sizeof(*map->tiles));
    if (!map->tiles) return false;
    map->tile_count = tile_count;
    return true;
}

static inline void rdna4mtl4_sparse_tex_placement_destroy(rdna4mtl4_sparse_tex_placement *map) {
    if (!map) return;
    free(map->tiles);
    memset(map, 0, sizeof *map);
}

static inline bool rdna4mtl4_sparse_tex_placement_set(rdna4mtl4_sparse_tex_placement *map, uint64_t idx,
                                                      rdna4mtl4_sparse_buf_binding binding) {
    if (!map || !map->tiles || idx >= map->tile_count) return false;
    const bool was = map->tiles[idx].mapped != 0u;
    const bool now = binding.mapped != 0u;
    if (!was && now) ++map->mapped_count;
    else if (was && !now && map->mapped_count > 0u) --map->mapped_count;
    map->tiles[idx] = now ? binding : (rdna4mtl4_sparse_buf_binding){0};
    return true;
}

static inline bool rdna4mtl4_sparse_tex_placement_get(const rdna4mtl4_sparse_tex_placement *map, uint64_t idx,
                                                      rdna4mtl4_sparse_buf_binding *out) {
    if (!map || !map->tiles || idx >= map->tile_count || !out) return false;
    *out = map->tiles[idx];
    return out->mapped != 0u;
}

// Deduplicated external timeline semaphore wait list for Metal 4 queue submissions.
// Capacity 24 accommodates up to 16 cross-process syncobj waits plus queue order and async-zero waits.
enum { RDNA4MTL4_MAX_EXT_WAITS = 24 };

typedef struct {
    VkSemaphore          sems[RDNA4MTL4_MAX_EXT_WAITS];
    uint64_t             vals[RDNA4MTL4_MAX_EXT_WAITS];
    VkPipelineStageFlags stages[RDNA4MTL4_MAX_EXT_WAITS];
    uint32_t             count;
} rdna4mtl4_ext_wait_list;

static inline VkPipelineStageFlags rdna4mtl4_ext_wait_sanitize_stage(VkPipelineStageFlags stage,
                                                                     bool is_compute_queue) {
    VkPipelineStageFlags st = stage ? stage : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    if (is_compute_queue) {
        st &= ~(VK_PIPELINE_STAGE_VERTEX_INPUT_BIT |
                VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT);
        if (st == 0u) {
            st = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
        }
    }
    return st;
}

static inline bool rdna4mtl4_ext_wait_add(rdna4mtl4_ext_wait_list *list,
                                          VkSemaphore sem,
                                          uint64_t val,
                                          VkPipelineStageFlags stage,
                                          bool is_compute_queue) {
    if (!list || sem == VK_NULL_HANDLE || val == 0ull) return true;
    const VkPipelineStageFlags eff_stage = rdna4mtl4_ext_wait_sanitize_stage(stage, is_compute_queue);
    for (uint32_t i = 0u; i < list->count; ++i) {
        if (list->sems[i] == sem) {
            if (val > list->vals[i]) list->vals[i] = val;
            list->stages[i] |= eff_stage;
            return true;
        }
    }
    if (list->count >= RDNA4MTL4_MAX_EXT_WAITS) return false;
    list->sems[list->count] = sem;
    list->vals[list->count] = val;
    list->stages[list->count] = eff_stage;
    list->count++;
    return true;
}

// Metal 4 ioaccel_vram shared-VRAM write publish gating:
// - At submission time, publish non-blockingly when a kernel timeline syncobj handle and
//   non-zero signal value are available.
// - At retirement time (after GPU completion fence), publish with (0, 0) if submission-time
//   publish did not occur or failed, guaranteeing dirtyLevel(0,0) before CPU IOSurfaceLock.
static inline bool rdna4mtl4_ioaccel_publish_on_submit(bool has_written_textures,
                                                       bool already_published,
                                                       uint32_t syncobj_handle,
                                                       uint64_t fence_value) {
    return has_written_textures && !already_published &&
           syncobj_handle != 0u && fence_value != 0ull;
}

static inline bool rdna4mtl4_ioaccel_publish_on_retire(bool has_written_textures,
                                                       bool already_published,
                                                       bool recording_ok) {
    return has_written_textures && !already_published && recording_ok;
}

/* Whether a failure ends the queue for good. Anything else fails only the work it happened to: a
 * later commit runs and later event signals are delivered. from_submit is set for an error
 * returned by vkQueueSubmit itself, where only running out of memory is known to have left the
 * queue untouched. */
static inline bool rdna4mtl4_fault_stops_queue(VkResult result, bool from_submit) {
    if (result == VK_SUCCESS) return false;
    if (result == VK_ERROR_DEVICE_LOST) return true;
    return from_submit && result != VK_ERROR_OUT_OF_HOST_MEMORY &&
           result != VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

#endif
