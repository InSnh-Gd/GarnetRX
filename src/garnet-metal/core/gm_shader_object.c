/*
 * gm_shader_object.c - VK_EXT_shader_object + VK_EXT_extended_dynamic_state3
 * implementation with binary disk caching, linked-stage fallback, and dirty-tracked state.
 *
 * SPDX-License-Identifier: MIT
 */
#include "gm_shader_object.h"

#include <fcntl.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <unistd.h>

static pthread_once_t g_so_env_once = PTHREAD_ONCE_INIT;
static bool           g_so_env_killed_cached = false;

static void gm_so_init_env_once(void) {
    const char *v = getenv("GARNET_SHADER_OBJECT");
    g_so_env_killed_cached = (v && strcmp(v, "0") == 0);
}

static bool gm_so_env_killed(const gm_vk_device_t *vkd) {
    if (vkd && vkd->plat.getenv_fn) {
        const char *v = vkd->plat.getenv_fn(vkd->plat.ctx, "GARNET_SHADER_OBJECT");
        return v && strcmp(v, "0") == 0;
    }
    pthread_once(&g_so_env_once, gm_so_init_env_once);
    return g_so_env_killed_cached;
}

bool gm_eds3_is_enabled(const gm_vk_device_t *vkd) {
    if (!vkd || !vkd->ok || vkd->is_ws) return false;
    if (!vkd->feats.extended_dynamic_state3) return false;
    if (!vkd->vk.cmd_set_polygon_mode ||
        !vkd->vk.cmd_set_depth_clamp_enable ||
        !vkd->vk.cmd_set_color_blend_enable ||
        !vkd->vk.cmd_set_color_blend_equation ||
        !vkd->vk.cmd_set_color_write_mask ||
        !vkd->vk.cmd_set_rasterization_samples ||
        !vkd->vk.cmd_set_sample_mask ||
        !vkd->vk.cmd_set_alpha_to_coverage_enable) {
        return false;
    }
    if (vkd->feats.eds3_depth_clip_enable && !vkd->vk.cmd_set_depth_clip_enable)
        return false;
    if (gm_so_env_killed(vkd)) return false;
    return true;
}

bool gm_so_is_enabled(const gm_vk_device_t *vkd) {
    if (!vkd || !vkd->ok || vkd->is_ws) return false;
    if (!vkd->feats.shader_object) return false;
    if (!gm_eds3_is_enabled(vkd)) return false;
    if (!vkd->vk.create_shaders || !vkd->vk.destroy_shader || !vkd->vk.cmd_bind_shaders)
        return false;
    /* All VUID-vkCmdDraw-None-086xx mandatory dynamic-state procs must be resolved. */
    if (!vkd->vk.cmd_set_viewport_with_count ||
        !vkd->vk.cmd_set_scissor_with_count ||
        !vkd->vk.cmd_set_vertex_input ||
        !vkd->vk.cmd_set_rasterizer_discard_enable ||
        !vkd->vk.cmd_set_depth_bias_enable ||
        !vkd->vk.cmd_set_depth_bias ||
        !vkd->vk.cmd_set_blend_constants ||
        !vkd->vk.cmd_set_stencil_compare_mask ||
        !vkd->vk.cmd_set_stencil_write_mask ||
        !vkd->vk.cmd_set_stencil_reference ||
        !vkd->vk.cmd_set_cull_mode ||
        !vkd->vk.cmd_set_front_face ||
        !vkd->vk.cmd_set_sample_mask ||
        !vkd->vk.cmd_set_alpha_to_one_enable ||
        !vkd->vk.cmd_set_logic_op_enable ||
        !vkd->cmd_set_line_width) {
        return false;
    }
    if (vkd->feats.depth_bounds && !vkd->cmd_set_depth_bounds_test_enable)
        return false;
    if (vkd->feats.sample_locations &&
        (!vkd->feats.eds3_sample_locations_enable || !vkd->cmd_set_sample_locations_enable)) {
        return false;
    }
    return true;
}

VkShaderStageFlagBits gm_so_stage_to_vk(gm_so_stage_t stage) {
    switch (stage) {
    case GM_SO_STAGE_VERTEX:   return VK_SHADER_STAGE_VERTEX_BIT;
    case GM_SO_STAGE_FRAGMENT: return VK_SHADER_STAGE_FRAGMENT_BIT;
    case GM_SO_STAGE_MESH:     return VK_SHADER_STAGE_MESH_BIT_EXT;
    case GM_SO_STAGE_TASK:     return VK_SHADER_STAGE_TASK_BIT_EXT;
    case GM_SO_STAGE_COMPUTE:  return VK_SHADER_STAGE_COMPUTE_BIT;
    default:                   return VK_SHADER_STAGE_VERTEX_BIT;
    }
}

VkShaderStageFlags gm_so_default_next_stage(gm_so_stage_t stage, bool has_fragment) {
    switch (stage) {
    case GM_SO_STAGE_VERTEX:   return has_fragment ? VK_SHADER_STAGE_FRAGMENT_BIT : 0u;
    case GM_SO_STAGE_TASK:     return VK_SHADER_STAGE_MESH_BIT_EXT;
    case GM_SO_STAGE_MESH:     return has_fragment ? VK_SHADER_STAGE_FRAGMENT_BIT : 0u;
    case GM_SO_STAGE_FRAGMENT:
    case GM_SO_STAGE_COMPUTE:
    default:                   return 0u;
    }
}

bool gm_so_compute_key(const gm_so_stage_desc_t *desc, gm_so_key_t *out_key) {
    if (!desc || !out_key || !desc->spirv_words || desc->spirv_bytes == 0u ||
        (desc->spirv_bytes & 3u) != 0u || desc->stage >= GM_SO_STAGE_COUNT) {
        return false;
    }
    memset(out_key, 0, sizeof(*out_key));
    const char *entry = (desc->entry_point && desc->entry_point[0]) ? desc->entry_point : "main";

    gm_sha256_ctx_t ctx;
    gm_sha256_init(&ctx);
    uint32_t meta[4] = {
        (uint32_t)desc->stage,
        (uint32_t)desc->next_stage,
        (uint32_t)desc->flags,
        (uint32_t)strlen(entry),
    };
    gm_sha256_update(&ctx, meta, sizeof(meta));
    gm_sha256_update(&ctx, entry, strlen(entry));
    gm_sha256_update(&ctx, &desc->layout_hash, sizeof(desc->layout_hash));
    gm_sha256_update(&ctx, desc->spirv_words, desc->spirv_bytes);
    if (desc->spec_info) {
        if (desc->spec_info->mapEntryCount > 0u && !desc->spec_info->pMapEntries)
            return false;
        if (desc->spec_info->dataSize > 0u && !desc->spec_info->pData)
            return false;
        uint32_t has_spec = 1u;
        uint32_t map_cnt = desc->spec_info->mapEntryCount;
        uint64_t data_sz = (uint64_t)desc->spec_info->dataSize;
        gm_sha256_update(&ctx, &has_spec, sizeof(has_spec));
        gm_sha256_update(&ctx, &map_cnt, sizeof(map_cnt));
        for (uint32_t i = 0u; i < map_cnt; ++i) {
            const VkSpecializationMapEntry *e = &desc->spec_info->pMapEntries[i];
            uint32_t cid = e->constantID;
            uint32_t off = e->offset;
            uint64_t sz = (uint64_t)e->size;
            gm_sha256_update(&ctx, &cid, sizeof(cid));
            gm_sha256_update(&ctx, &off, sizeof(off));
            gm_sha256_update(&ctx, &sz, sizeof(sz));
        }
        gm_sha256_update(&ctx, &data_sz, sizeof(data_sz));
        if (desc->spec_info->dataSize > 0u) {
            gm_sha256_update(&ctx, desc->spec_info->pData, desc->spec_info->dataSize);
        }
    } else {
        uint32_t has_spec = 0u;
        gm_sha256_update(&ctx, &has_spec, sizeof(has_spec));
    }
    gm_sha256_final(&ctx, out_key->key_sha256);

    out_key->stage = desc->stage;
    out_key->next_stage = desc->next_stage;
    out_key->flags = desc->flags;
    out_key->layout_hash = desc->layout_hash;
    return true;
}

static bool gm_so_keys_equal(const gm_so_key_t *a, const gm_so_key_t *b) {
    return a->stage == b->stage &&
           a->next_stage == b->next_stage &&
           a->flags == b->flags &&
           a->layout_hash == b->layout_hash &&
           memcmp(a->key_sha256, b->key_sha256, 32u) == 0;
}

static int gm_so_format_blob_path(const char *dir, const gm_so_key_t *key,
                                  char *out_path, size_t cap) {
    if (!dir || !dir[0] || !key || !out_path || cap < 96u) return -EINVAL;
    char hex[65];
    gm_hex_encode(key->key_sha256, 32u, hex);
    int n = snprintf(out_path, cap, "%s/gmso-s%u-%s.bin", dir, (unsigned)key->stage, hex);
    if (n <= 0 || (size_t)n >= cap) return -ENAMETOOLONG;
    return 0;
}

static int gm_so_load_binary_blob(const gm_vk_device_t *vkd,
                                  const char *path,
                                  const gm_so_key_t *key,
                                  uint8_t **out_data,
                                  size_t *out_len) {
    *out_data = NULL;
    *out_len = 0u;
    if (!vkd || !path || !key) return -EINVAL;

    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return -errno;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        (uint64_t)st.st_size < sizeof(gm_so_bin_hdr_t)) {
        close(fd);
        return -EINVAL;
    }

    gm_so_bin_hdr_t hdr;
    if (read(fd, &hdr, sizeof(hdr)) != (ssize_t)sizeof(hdr)) {
        close(fd);
        return -EIO;
    }

    if (hdr.magic != GM_SO_BIN_MAGIC || hdr.version != GM_SO_BIN_VERSION ||
        hdr.vendor_id != vkd->props.vendorID || hdr.device_id != vkd->props.deviceID ||
        memcmp(hdr.cache_uuid, vkd->props.pipelineCacheUUID, VK_UUID_SIZE) != 0 ||
        hdr.stage != (uint32_t)key->stage ||
        hdr.next_stage != (uint32_t)key->next_stage ||
        hdr.flags != (uint32_t)key->flags ||
        hdr.layout_hash != key->layout_hash ||
        memcmp(hdr.key_sha256, key->key_sha256, 32u) != 0 ||
        hdr.binary_len == 0u || hdr.binary_len > GM_SO_MAX_BIN_BYTES ||
        (uint64_t)st.st_size != sizeof(gm_so_bin_hdr_t) + (uint64_t)hdr.binary_len) {
        close(fd);
        return -EINVAL;
    }

    uint8_t *buf = (uint8_t *)malloc(hdr.binary_len);
    if (!buf) {
        close(fd);
        return -ENOMEM;
    }
    size_t got = 0u;
    while (got < hdr.binary_len) {
        ssize_t n = read(fd, buf + got, hdr.binary_len - got);
        if (n <= 0) {
            free(buf);
            close(fd);
            return -EIO;
        }
        got += (size_t)n;
    }
    close(fd);

    if (gm_fnv1a64(buf, hdr.binary_len) != hdr.fnv1a64) {
        free(buf);
        return -EINVAL;
    }
    *out_data = buf;
    *out_len = hdr.binary_len;
    return 0;
}

static int gm_so_save_binary_blob(const gm_vk_device_t *vkd,
                                  const char *path,
                                  const gm_so_key_t *key,
                                  const uint8_t *data,
                                  size_t len) {
    if (!vkd || !path || !key || !data || len == 0u || len > GM_SO_MAX_BIN_BYTES)
        return -EINVAL;

    static _Atomic uint32_t g_gm_so_tmp_seq = 0u;
    uint32_t seq = atomic_fetch_add_explicit(&g_gm_so_tmp_seq, 1u, memory_order_relaxed);
    char tmp_path[768];
    int wn = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%u.%u", path, (unsigned)getpid(), seq);
    if (wn <= 0 || (size_t)wn >= sizeof(tmp_path)) return -ENAMETOOLONG;

    (void)unlink(tmp_path);
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return -errno;

    gm_so_bin_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = GM_SO_BIN_MAGIC;
    hdr.version = GM_SO_BIN_VERSION;
    hdr.vendor_id = vkd->props.vendorID;
    hdr.device_id = vkd->props.deviceID;
    memcpy(hdr.cache_uuid, vkd->props.pipelineCacheUUID, VK_UUID_SIZE);
    hdr.stage = (uint32_t)key->stage;
    hdr.next_stage = (uint32_t)key->next_stage;
    hdr.flags = (uint32_t)key->flags;
    hdr.binary_len = (uint32_t)len;
    memcpy(hdr.key_sha256, key->key_sha256, 32u);
    hdr.layout_hash = key->layout_hash;
    hdr.fnv1a64 = gm_fnv1a64(data, len);

    if (write(fd, &hdr, sizeof(hdr)) != (ssize_t)sizeof(hdr)) {
        int e = errno ? errno : EIO;
        close(fd);
        (void)unlink(tmp_path);
        return -e;
    }
    size_t sent = 0u;
    while (sent < len) {
        ssize_t n = write(fd, data + sent, len - sent);
        if (n <= 0) {
            int e = errno ? errno : EIO;
            close(fd);
            (void)unlink(tmp_path);
            return -e;
        }
        sent += (size_t)n;
    }

    int fs_rc = vkd->plat.fsync_fn ? vkd->plat.fsync_fn(vkd->plat.ctx, fd) : fsync(fd);
    if (fs_rc != 0) {
        int e = errno;
        if (e != EPERM && e != EACCES && e != ENOTSUP && e != EOPNOTSUPP && e != EINVAL) {
            close(fd);
            (void)unlink(tmp_path);
            return -e;
        }
    }
    close(fd);

    if (rename(tmp_path, path) != 0) {
        int e = errno ? errno : EIO;
        (void)unlink(tmp_path);
        return -e;
    }
    return 0;
}

void gm_so_mgr_init(gm_so_mgr_t *mgr, gm_vk_device_t *vkd) {
    if (!mgr) return;
    memset(mgr, 0, sizeof(*mgr));
    mgr->vkd = vkd;
    gm_mutex_init(&mgr->mu, GM_LOCK_RANK_CACHE, "shader_object_cache_mu");
}

static bool gm_so_retire_push_locked(gm_so_mgr_t *mgr, VkShaderEXT sh, uint64_t serial) {
    if (sh == VK_NULL_HANDLE) return true;
    if (mgr->retired_count == mgr->retired_cap) {
        size_t next_cap = mgr->retired_cap ? (mgr->retired_cap * 2u) : 64u;
        gm_so_retired_t *next =
            (gm_so_retired_t *)realloc(mgr->retired, next_cap * sizeof(gm_so_retired_t));
        if (!next) return false;
        mgr->retired = next;
        mgr->retired_cap = next_cap;
    }
    mgr->retired[mgr->retired_count++] = (gm_so_retired_t){
        .shader = sh,
        .retire_serial = serial,
    };
    mgr->deferred_retirements++;
    return true;
}

void gm_so_mgr_set_serial(gm_so_mgr_t *mgr, uint64_t current_serial) {
    if (!mgr) return;
    gm_mutex_lock(&mgr->mu);
    if (current_serial > mgr->current_serial) {
        mgr->current_serial = current_serial;
    }
    gm_mutex_unlock(&mgr->mu);
}

bool gm_so_mgr_retire(gm_so_mgr_t *mgr, VkShaderEXT shader, uint64_t retire_serial) {
    if (!mgr || shader == VK_NULL_HANDLE) return false;
    gm_mutex_lock(&mgr->mu);
    bool ok = gm_so_retire_push_locked(mgr, shader, retire_serial);
    gm_mutex_unlock(&mgr->mu);
    return ok;
}

uint32_t gm_so_mgr_reap(gm_so_mgr_t *mgr, uint64_t completed_serial) {
    if (!mgr) return 0u;
    VkShaderEXT stack_batch[64];
    VkShaderEXT *to_destroy = stack_batch;
    size_t destroy_cnt = 0u;
    size_t destroy_cap = 64u;
    bool heap_batch = false;

    gm_mutex_lock(&mgr->mu);
    size_t keep = 0u;
    for (size_t i = 0u; i < mgr->retired_count; ++i) {
        if (mgr->retired[i].retire_serial <= completed_serial) {
            if (destroy_cnt == destroy_cap) {
                size_t ncap = destroy_cap * 2u;
                VkShaderEXT *nb = heap_batch
                                      ? (VkShaderEXT *)realloc(to_destroy, ncap * sizeof(VkShaderEXT))
                                      : (VkShaderEXT *)malloc(ncap * sizeof(VkShaderEXT));
                if (nb) {
                    if (!heap_batch) {
                        memcpy(nb, stack_batch, destroy_cnt * sizeof(VkShaderEXT));
                        heap_batch = true;
                    }
                    to_destroy = nb;
                    destroy_cap = ncap;
                } else {
                    /* OOM growing temp batch: keep entry for next reap call. */
                    mgr->retired[keep++] = mgr->retired[i];
                    continue;
                }
            }
            to_destroy[destroy_cnt++] = mgr->retired[i].shader;
        } else {
            mgr->retired[keep++] = mgr->retired[i];
        }
    }
    mgr->retired_count = keep;
    mgr->reaped_shaders += destroy_cnt;
    gm_mutex_unlock(&mgr->mu);

    if (mgr->vkd && mgr->vkd->vk.destroy_shader) {
        for (size_t i = 0u; i < destroy_cnt; ++i) {
            if (to_destroy[i] != VK_NULL_HANDLE) {
                mgr->vkd->vk.destroy_shader(mgr->vkd->dev, to_destroy[i], NULL);
            }
        }
    }
    if (heap_batch) free(to_destroy);
    return (uint32_t)destroy_cnt;
}

void gm_so_mgr_destroy(gm_so_mgr_t *mgr) {
    if (!mgr) return;
    gm_mutex_lock(&mgr->mu);
    for (uint32_t i = 0u; i < GM_SO_CACHE_CAP; ++i) {
        if (mgr->entries[i].occupied && mgr->entries[i].shader != VK_NULL_HANDLE) {
            if (mgr->vkd && mgr->vkd->vk.destroy_shader) {
                mgr->vkd->vk.destroy_shader(mgr->vkd->dev, mgr->entries[i].shader, NULL);
            }
            mgr->entries[i].shader = VK_NULL_HANDLE;
            mgr->entries[i].occupied = false;
        }
    }
    for (size_t i = 0u; i < mgr->retired_count; ++i) {
        if (mgr->retired[i].shader != VK_NULL_HANDLE && mgr->vkd && mgr->vkd->vk.destroy_shader) {
            mgr->vkd->vk.destroy_shader(mgr->vkd->dev, mgr->retired[i].shader, NULL);
        }
    }
    free(mgr->retired);
    mgr->retired = NULL;
    mgr->retired_count = 0u;
    mgr->retired_cap = 0u;
    gm_mutex_unlock(&mgr->mu);
    gm_mutex_destroy(&mgr->mu);
}

static VkShaderCreateInfoEXT gm_so_fill_ci(const gm_so_stage_desc_t *desc,
                                           VkShaderCodeTypeEXT code_type,
                                           const void *code,
                                           size_t code_size,
                                           VkShaderCreateFlagsEXT extra_flags) {
    VkShaderCreateInfoEXT ci;
    memset(&ci, 0, sizeof(ci));
    ci.sType = VK_STRUCTURE_TYPE_SHADER_CREATE_INFO_EXT;
    ci.flags = desc->flags | extra_flags;
    ci.stage = gm_so_stage_to_vk(desc->stage);
    ci.nextStage = desc->next_stage;
    ci.codeType = code_type;
    ci.codeSize = code_size;
    ci.pCode = code;
    ci.pName = (desc->entry_point && desc->entry_point[0]) ? desc->entry_point : "main";
    ci.setLayoutCount = desc->set_layout_count;
    ci.pSetLayouts = desc->set_layouts;
    ci.pushConstantRangeCount = desc->push_range_count;
    ci.pPushConstantRanges = desc->push_ranges;
    ci.pSpecializationInfo = desc->spec_info;
    return ci;
}

VkResult gm_so_get_or_create_stage(gm_so_mgr_t *mgr,
                                   const gm_so_stage_desc_t *desc,
                                   VkShaderEXT *out_shader,
                                   bool *out_from_binary_cache) {
    if (out_shader) *out_shader = VK_NULL_HANDLE;
    if (out_from_binary_cache) *out_from_binary_cache = false;
    if (!mgr || !desc || !out_shader) return VK_ERROR_INITIALIZATION_FAILED;
    if (!gm_so_is_enabled(mgr->vkd)) return VK_ERROR_FEATURE_NOT_PRESENT;

    gm_so_key_t key;
    if (!gm_so_compute_key(desc, &key)) return VK_ERROR_INITIALIZATION_FAILED;

    /* 1. Fast in-memory cache lookup. */
    gm_mutex_lock(&mgr->mu);
    for (uint32_t i = 0u; i < GM_SO_CACHE_CAP; ++i) {
        if (mgr->entries[i].occupied && gm_so_keys_equal(&mgr->entries[i].key, &key)) {
            mgr->entries[i].lru_tick = ++mgr->lru_clock;
            mgr->entries[i].refcnt++;
            mgr->mem_hits++;
            *out_shader = mgr->entries[i].shader;
            gm_mutex_unlock(&mgr->mu);
            return VK_SUCCESS;
        }
    }
    gm_mutex_unlock(&mgr->mu);

    VkShaderEXT shader = VK_NULL_HANDLE;
    bool from_bin = false;
    char blob_path[640];
    bool has_disk = (desc->disk_cache_dir && desc->disk_cache_dir[0] &&
                     gm_so_format_blob_path(desc->disk_cache_dir, &key,
                                            blob_path, sizeof(blob_path)) == 0);

    /* 2. Disk binary fast-reload (VK_SHADER_CODE_TYPE_BINARY_EXT). */
    if (has_disk) {
        uint8_t *bin_data = NULL;
        size_t bin_len = 0u;
        if (gm_so_load_binary_blob(mgr->vkd, blob_path, &key, &bin_data, &bin_len) == 0) {
            VkShaderCreateInfoEXT bci = gm_so_fill_ci(desc, VK_SHADER_CODE_TYPE_BINARY_EXT,
                                                      bin_data, bin_len, 0u);
            VkResult br = mgr->vkd->vk.create_shaders(mgr->vkd->dev, 1u, &bci, NULL, &shader);
            free(bin_data);
            if (br == VK_SUCCESS && shader != VK_NULL_HANDLE) {
                from_bin = true;
                gm_mutex_lock(&mgr->mu);
                mgr->disk_binary_hits++;
                gm_mutex_unlock(&mgr->mu);
            } else {
                /* Stale or incompatible driver binary: discard and recompile from SPIR-V. */
                (void)unlink(blob_path);
                shader = VK_NULL_HANDLE;
                gm_mutex_lock(&mgr->mu);
                mgr->incompatible_reloads++;
                mgr->disk_binary_misses++;
                gm_mutex_unlock(&mgr->mu);
            }
        } else {
            gm_mutex_lock(&mgr->mu);
            mgr->disk_binary_misses++;
            gm_mutex_unlock(&mgr->mu);
        }
    }

    /* 3. Single-stage SPIR-V compile fallback. */
    if (shader == VK_NULL_HANDLE) {
        VkShaderCreateInfoEXT sci = gm_so_fill_ci(desc, VK_SHADER_CODE_TYPE_SPIRV_EXT,
                                                  desc->spirv_words, desc->spirv_bytes, 0u);
        VkResult sr = mgr->vkd->vk.create_shaders(mgr->vkd->dev, 1u, &sci, NULL, &shader);
        if (sr != VK_SUCCESS || shader == VK_NULL_HANDLE) {
            return (sr != VK_SUCCESS) ? sr : VK_ERROR_INITIALIZATION_FAILED;
        }
        gm_mutex_lock(&mgr->mu);
        mgr->spirv_compiles++;
        gm_mutex_unlock(&mgr->mu);

        /* 4. Extract & persist compiled binary for future fast-reload. */
        if (has_disk && mgr->vkd->vk.get_shader_binary_data) {
            size_t bsz = 0u;
            if (mgr->vkd->vk.get_shader_binary_data(mgr->vkd->dev, shader, &bsz, NULL) == VK_SUCCESS &&
                bsz > 0u && bsz <= GM_SO_MAX_BIN_BYTES) {
                uint8_t *bbuf = (uint8_t *)malloc(bsz);
                if (bbuf) {
                    if (mgr->vkd->vk.get_shader_binary_data(mgr->vkd->dev, shader, &bsz, bbuf) == VK_SUCCESS &&
                        gm_so_save_binary_blob(mgr->vkd, blob_path, &key, bbuf, bsz) == 0) {
                        gm_mutex_lock(&mgr->mu);
                        mgr->binary_saves++;
                        gm_mutex_unlock(&mgr->mu);
                    }
                    free(bbuf);
                }
            }
        }
    }

    /* 5. Insert into bounded LRU cache (deduplicating concurrent compiles).
     * Never evict entries with refcnt > 0; never destroy an LRU-evicted VkShaderEXT
     * immediately — defer it to the serial-tagged retirement queue until GPU completion. */
    VkShaderEXT destroy_unreferenced_dup = VK_NULL_HANDLE;
    gm_mutex_lock(&mgr->mu);
    int free_idx = -1;
    int lru_idx = -1;
    uint64_t lru_min = UINT64_MAX;
    for (uint32_t i = 0u; i < GM_SO_CACHE_CAP; ++i) {
        if (mgr->entries[i].occupied) {
            if (gm_so_keys_equal(&mgr->entries[i].key, &key)) {
                /* Another thread won the race: our fresh handle was never exposed, safe to destroy. */
                destroy_unreferenced_dup = shader;
                shader = mgr->entries[i].shader;
                mgr->entries[i].lru_tick = ++mgr->lru_clock;
                mgr->entries[i].refcnt++;
                goto done_insert;
            }
            if (mgr->entries[i].refcnt == 0u && mgr->entries[i].lru_tick < lru_min) {
                lru_min = mgr->entries[i].lru_tick;
                lru_idx = (int)i;
            }
        } else if (free_idx < 0) {
            free_idx = (int)i;
        }
    }
    if (free_idx < 0) {
        if (lru_idx < 0) {
            /* All cache slots are actively referenced (refcnt > 0); fail closed so caller
             * falls back to linked-pair or standard VkPipeline without evicting live handles. */
            gm_mutex_unlock(&mgr->mu);
            if (mgr->vkd->vk.destroy_shader) {
                mgr->vkd->vk.destroy_shader(mgr->vkd->dev, shader, NULL);
            }
            return VK_ERROR_OUT_OF_POOL_MEMORY;
        }
        free_idx = lru_idx;
        VkShaderEXT evicted = mgr->entries[free_idx].shader;
        if (!gm_so_retire_push_locked(mgr, evicted, mgr->current_serial)) {
            /* OOM extending retirement queue: keep existing cache entry intact and retire new handle later. */
            gm_mutex_unlock(&mgr->mu);
            if (mgr->vkd->vk.destroy_shader) {
                mgr->vkd->vk.destroy_shader(mgr->vkd->dev, shader, NULL);
            }
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        mgr->evictions++;
    }
    mgr->entries[free_idx].key = key;
    mgr->entries[free_idx].shader = shader;
    mgr->entries[free_idx].lru_tick = ++mgr->lru_clock;
    mgr->entries[free_idx].refcnt = 1u;
    mgr->entries[free_idx].occupied = true;

done_insert:
    gm_mutex_unlock(&mgr->mu);

    if (destroy_unreferenced_dup != VK_NULL_HANDLE && mgr->vkd->vk.destroy_shader) {
        mgr->vkd->vk.destroy_shader(mgr->vkd->dev, destroy_unreferenced_dup, NULL);
    }

    *out_shader = shader;
    if (out_from_binary_cache) *out_from_binary_cache = from_bin;
    return VK_SUCCESS;
}

void gm_so_release_stage(gm_so_mgr_t *mgr, VkShaderEXT shader) {
    if (!mgr || shader == VK_NULL_HANDLE) return;
    gm_mutex_lock(&mgr->mu);
    for (uint32_t i = 0u; i < GM_SO_CACHE_CAP; ++i) {
        if (mgr->entries[i].occupied && mgr->entries[i].shader == shader) {
            if (mgr->entries[i].refcnt > 0u) {
                mgr->entries[i].refcnt--;
            }
            break;
        }
    }
    gm_mutex_unlock(&mgr->mu);
}

VkResult gm_so_create_linked_pair(gm_so_mgr_t *mgr,
                                  const gm_so_stage_desc_t *first_stage,
                                  const gm_so_stage_desc_t *second_stage,
                                  VkShaderEXT out_shaders[2]) {
    if (!out_shaders) return VK_ERROR_INITIALIZATION_FAILED;
    out_shaders[0] = VK_NULL_HANDLE;
    out_shaders[1] = VK_NULL_HANDLE;
    if (!mgr || !first_stage || !second_stage) return VK_ERROR_INITIALIZATION_FAILED;
    if (!gm_so_is_enabled(mgr->vkd)) return VK_ERROR_FEATURE_NOT_PRESENT;

    gm_so_key_t k0, k1;
    if (!gm_so_compute_key(first_stage, &k0) || !gm_so_compute_key(second_stage, &k1))
        return VK_ERROR_INITIALIZATION_FAILED;

    VkShaderCreateInfoEXT cis[2];
    cis[0] = gm_so_fill_ci(first_stage, VK_SHADER_CODE_TYPE_SPIRV_EXT,
                           first_stage->spirv_words, first_stage->spirv_bytes,
                           VK_SHADER_CREATE_LINK_STAGE_BIT_EXT);
    cis[1] = gm_so_fill_ci(second_stage, VK_SHADER_CODE_TYPE_SPIRV_EXT,
                           second_stage->spirv_words, second_stage->spirv_bytes,
                           VK_SHADER_CREATE_LINK_STAGE_BIT_EXT);

    VkResult r = mgr->vkd->vk.create_shaders(mgr->vkd->dev, 2u, cis, NULL, out_shaders);
    if (r != VK_SUCCESS) {
        for (uint32_t i = 0u; i < 2u; ++i) {
            if (out_shaders[i] != VK_NULL_HANDLE && mgr->vkd->vk.destroy_shader) {
                mgr->vkd->vk.destroy_shader(mgr->vkd->dev, out_shaders[i], NULL);
            }
            out_shaders[i] = VK_NULL_HANDLE;
        }
        return r;
    }

    gm_mutex_lock(&mgr->mu);
    mgr->linked_fallbacks++;
    gm_mutex_unlock(&mgr->mu);
    return VK_SUCCESS;
}

void gm_so_destroy_shader(const gm_vk_device_t *vkd, VkShaderEXT shader) {
    if (!vkd || shader == VK_NULL_HANDLE || !vkd->vk.destroy_shader) return;
    vkd->vk.destroy_shader(vkd->dev, shader, NULL);
}

bool gm_so_cmd_bind_graphics(const gm_vk_device_t *vkd,
                             VkCommandBuffer cmd,
                             VkShaderEXT vs,
                             VkShaderEXT fs,
                             VkShaderEXT task,
                             VkShaderEXT mesh) {
    if (!gm_so_is_enabled(vkd) || cmd == VK_NULL_HANDLE) return false;
    /* Reject invalid stage combinations: mixing vertex with task/mesh, task without mesh,
     * or requesting task/mesh stages when VK_EXT_mesh_shader is not enabled. */
    const bool has_mesh_pipeline = (task != VK_NULL_HANDLE || mesh != VK_NULL_HANDLE);
    if (vs != VK_NULL_HANDLE && has_mesh_pipeline) return false;
    if (task != VK_NULL_HANDLE && mesh == VK_NULL_HANDLE) return false;
    if (has_mesh_pipeline && !vkd->feats.mesh_shader) return false;

    const VkShaderStageFlagBits stages[7] = {
        VK_SHADER_STAGE_VERTEX_BIT,
        VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT,
        VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT,
        VK_SHADER_STAGE_GEOMETRY_BIT,
        VK_SHADER_STAGE_FRAGMENT_BIT,
        VK_SHADER_STAGE_TASK_BIT_EXT,
        VK_SHADER_STAGE_MESH_BIT_EXT,
    };
    const VkShaderEXT shaders[7] = {
        vs,
        VK_NULL_HANDLE,
        VK_NULL_HANDLE,
        VK_NULL_HANDLE,
        fs,
        task,
        mesh,
    };
    uint32_t count = vkd->feats.mesh_shader ? 7u : 5u;
    vkd->vk.cmd_bind_shaders(cmd, count, stages, shaders);
    return true;
}

bool gm_so_cmd_unbind_graphics(const gm_vk_device_t *vkd,
                               VkCommandBuffer cmd) {
    if (!vkd || !vkd->ok || cmd == VK_NULL_HANDLE || !vkd->vk.cmd_bind_shaders)
        return false;
    const VkShaderStageFlagBits stages[7] = {
        VK_SHADER_STAGE_VERTEX_BIT,
        VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT,
        VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT,
        VK_SHADER_STAGE_GEOMETRY_BIT,
        VK_SHADER_STAGE_FRAGMENT_BIT,
        VK_SHADER_STAGE_TASK_BIT_EXT,
        VK_SHADER_STAGE_MESH_BIT_EXT,
    };
    const VkShaderEXT nulls[7] = {
        VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE,
        VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE,
    };
    uint32_t count = vkd->feats.mesh_shader ? 7u : 5u;
    vkd->vk.cmd_bind_shaders(cmd, count, stages, nulls);
    return true;
}

bool gm_so_cmd_bind_compute(const gm_vk_device_t *vkd,
                            VkCommandBuffer cmd,
                            VkShaderEXT cs) {
    if (!gm_so_is_enabled(vkd) || cmd == VK_NULL_HANDLE || cs == VK_NULL_HANDLE)
        return false;
    const VkShaderStageFlagBits stage = VK_SHADER_STAGE_COMPUTE_BIT;
    vkd->vk.cmd_bind_shaders(cmd, 1u, &stage, &cs);
    return true;
}

VkFormat gm_so_mtl_vertex_format_to_vk(uint32_t mtl_fmt) {
    /* Apple MTLVertexFormat numeric ABI values (Metal/MTLVertexDescriptor.h).
     * Formats not natively fetchable as Vulkan vertex inputs fail closed to UNDEFINED. */
    switch (mtl_fmt) {
    case 1u:  return VK_FORMAT_R8G8_UINT;                  /* UChar2 */
    case 2u:  return VK_FORMAT_R8G8B8_UINT;                /* UChar3 */
    case 3u:  return VK_FORMAT_R8G8B8A8_UINT;              /* UChar4 */
    case 4u:  return VK_FORMAT_R8G8_SINT;                  /* Char2 */
    case 5u:  return VK_FORMAT_R8G8B8_SINT;                /* Char3 */
    case 6u:  return VK_FORMAT_R8G8B8A8_SINT;              /* Char4 */
    case 7u:  return VK_FORMAT_R8G8_UNORM;                 /* UChar2Normalized */
    case 8u:  return VK_FORMAT_R8G8B8_UNORM;               /* UChar3Normalized */
    case 9u:  return VK_FORMAT_R8G8B8A8_UNORM;             /* UChar4Normalized */
    case 10u: return VK_FORMAT_R8G8_SNORM;                 /* Char2Normalized */
    case 11u: return VK_FORMAT_R8G8B8_SNORM;               /* Char3Normalized */
    case 12u: return VK_FORMAT_R8G8B8A8_SNORM;             /* Char4Normalized */
    case 13u: return VK_FORMAT_R16G16_UINT;                /* UShort2 */
    case 14u: return VK_FORMAT_R16G16B16_UINT;             /* UShort3 */
    case 15u: return VK_FORMAT_R16G16B16A16_UINT;          /* UShort4 */
    case 16u: return VK_FORMAT_R16G16_SINT;                /* Short2 */
    case 17u: return VK_FORMAT_R16G16B16_SINT;             /* Short3 */
    case 18u: return VK_FORMAT_R16G16B16A16_SINT;          /* Short4 */
    case 19u: return VK_FORMAT_R16G16_UNORM;               /* UShort2Normalized */
    case 20u: return VK_FORMAT_R16G16B16_UNORM;            /* UShort3Normalized */
    case 21u: return VK_FORMAT_R16G16B16A16_UNORM;         /* UShort4Normalized */
    case 22u: return VK_FORMAT_R16G16_SNORM;               /* Short2Normalized */
    case 23u: return VK_FORMAT_R16G16B16_SNORM;            /* Short3Normalized */
    case 24u: return VK_FORMAT_R16G16B16A16_SNORM;         /* Short4Normalized */
    case 25u: return VK_FORMAT_R16G16_SFLOAT;              /* Half2 */
    case 26u: return VK_FORMAT_R16G16B16_SFLOAT;           /* Half3 */
    case 27u: return VK_FORMAT_R16G16B16A16_SFLOAT;        /* Half4 */
    case 28u: return VK_FORMAT_R32_SFLOAT;                 /* Float */
    case 29u: return VK_FORMAT_R32G32_SFLOAT;              /* Float2 */
    case 30u: return VK_FORMAT_R32G32B32_SFLOAT;           /* Float3 */
    case 31u: return VK_FORMAT_R32G32B32A32_SFLOAT;        /* Float4 */
    case 32u: return VK_FORMAT_R32_SINT;                   /* Int */
    case 33u: return VK_FORMAT_R32G32_SINT;                /* Int2 */
    case 34u: return VK_FORMAT_R32G32B32_SINT;             /* Int3 */
    case 35u: return VK_FORMAT_R32G32B32A32_SINT;          /* Int4 */
    case 36u: return VK_FORMAT_R32_UINT;                   /* UInt */
    case 37u: return VK_FORMAT_R32G32_UINT;                /* UInt2 */
    case 38u: return VK_FORMAT_R32G32B32_UINT;             /* UInt3 */
    case 39u: return VK_FORMAT_R32G32B32A32_UINT;          /* UInt4 */
    case 40u: return VK_FORMAT_A2B10G10R10_SNORM_PACK32;   /* Int1010102Normalized */
    case 41u: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;   /* UInt1010102Normalized */
    case 42u: return VK_FORMAT_B8G8R8A8_UNORM;             /* UChar4Normalized_BGRA */
    case 45u: return VK_FORMAT_R8_UINT;                    /* UChar */
    case 46u: return VK_FORMAT_R8_SINT;                    /* Char */
    case 47u: return VK_FORMAT_R8_UNORM;                   /* UCharNormalized */
    case 48u: return VK_FORMAT_R8_SNORM;                   /* CharNormalized */
    case 49u: return VK_FORMAT_R16_UINT;                   /* UShort */
    case 50u: return VK_FORMAT_R16_SINT;                   /* Short */
    case 51u: return VK_FORMAT_R16_UNORM;                  /* UShortNormalized */
    case 52u: return VK_FORMAT_R16_SNORM;                  /* ShortNormalized */
    case 53u: return VK_FORMAT_R16_SFLOAT;                 /* Half */
    case 54u: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;    /* FloatRG11B10 */
    default:  return VK_FORMAT_UNDEFINED;
    }
}

bool gm_so_translate_vertex_input(const gm_vk_device_t *vkd,
                                  const gm_so_vtx_binding_in_t *bindings_in,
                                  uint32_t binding_count,
                                  const gm_so_vtx_attr_in_t *attrs_in,
                                  uint32_t attr_count,
                                  const garnet_vdiv_caps_t *vdiv_caps,
                                  gm_so_vertex_input_t *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (binding_count > GM_SO_MAX_VTX_BINDINGS || attr_count > GM_SO_MAX_VTX_ATTRS)
        return false;
    if (binding_count > 0u && !bindings_in) return false;
    if (attr_count > 0u && (!attrs_in || binding_count == 0u)) return false;

    const uint32_t max_binds  = (vkd && vkd->props.limits.maxVertexInputBindings)
                                    ? vkd->props.limits.maxVertexInputBindings : 0u;
    const uint32_t max_attrs  = (vkd && vkd->props.limits.maxVertexInputAttributes)
                                    ? vkd->props.limits.maxVertexInputAttributes : 0u;
    const uint32_t max_stride = (vkd && vkd->props.limits.maxVertexInputBindingStride)
                                    ? vkd->props.limits.maxVertexInputBindingStride : 0u;
    const uint32_t max_offset = (vkd && vkd->props.limits.maxVertexInputAttributeOffset)
                                    ? vkd->props.limits.maxVertexInputAttributeOffset : 0u;

    if (max_binds && binding_count > max_binds) return false;
    if (max_attrs && attr_count > max_attrs) return false;

    for (uint32_t i = 0u; i < binding_count; ++i) {
        const gm_so_vtx_binding_in_t *in = &bindings_in[i];
        if (max_binds && in->binding >= max_binds) return false;
        for (uint32_t j = 0u; j < i; ++j) {
            if (out->bindings[j].binding == in->binding) return false;
        }

        const bool is_dyn = in->dynamic_stride || (in->stride == GM_SO_STRIDE_DYNAMIC);
        if (!is_dyn && max_stride && in->stride > max_stride) return false;

        uint32_t divisor = 1u;
        int need_ext = 0;
        if (!garnet_vdiv_validate(in->step_function, in->step_rate, vdiv_caps, &divisor, &need_ext))
            return false;

        VkVertexInputRate rate = VK_VERTEX_INPUT_RATE_VERTEX;
        if (in->step_function == GARNET_VSTEP_PER_VERTEX) {
            rate = VK_VERTEX_INPUT_RATE_VERTEX;
            divisor = 1u;
        } else if (in->step_function == GARNET_VSTEP_PER_INSTANCE) {
            rate = VK_VERTEX_INPUT_RATE_INSTANCE;
        } else if (in->step_function == GARNET_VSTEP_CONSTANT) {
            /* Vulkan represents constant vertex streams as INSTANCE rate with divisor=0,
             * which requires VK_EXT_vertex_attribute_divisor zero-divisor support. */
            if (!vdiv_caps || !vdiv_caps->supported || !vdiv_caps->zero_divisor)
                return false;
            rate = VK_VERTEX_INPUT_RATE_INSTANCE;
            divisor = 0u;
        } else {
            return false;
        }

        out->bindings[i] = (VkVertexInputBindingDescription2EXT){
            .sType     = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT,
            .pNext     = NULL,
            .binding   = in->binding,
            .stride    = is_dyn ? 0u : in->stride,
            .inputRate = rate,
            .divisor   = divisor,
        };
        out->buffer_indices[i] = in->buffer_index;
        out->dynamic_stride[i] = is_dyn;
        if (is_dyn) out->has_dynamic_stride = true;
    }
    out->binding_count = binding_count;

    for (uint32_t i = 0u; i < attr_count; ++i) {
        const gm_so_vtx_attr_in_t *in = &attrs_in[i];
        if (max_attrs && in->location >= max_attrs) return false;
        if (max_offset && in->offset > max_offset) return false;
        for (uint32_t j = 0u; j < i; ++j) {
            if (out->attrs[j].location == in->location) return false;
        }

        bool found_binding = false;
        for (uint32_t b = 0u; b < binding_count; ++b) {
            if (out->bindings[b].binding == in->binding) {
                found_binding = true;
                break;
            }
        }
        if (!found_binding) return false;

        VkFormat fmt = (in->vk_format != VK_FORMAT_UNDEFINED)
                           ? in->vk_format
                           : gm_so_mtl_vertex_format_to_vk(in->mtl_format);
        if (fmt == VK_FORMAT_UNDEFINED) return false;

        out->attrs[i] = (VkVertexInputAttributeDescription2EXT){
            .sType    = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT,
            .pNext    = NULL,
            .location = in->location,
            .binding  = in->binding,
            .format   = fmt,
            .offset   = in->offset,
        };
    }
    out->attr_count = attr_count;
    return true;
}

bool gm_so_cmd_emit_vertex_input(const gm_vk_device_t *vkd,
                                 VkCommandBuffer cmd,
                                 const gm_so_vertex_input_t *vi,
                                 const uint32_t *runtime_strides,
                                 uint32_t runtime_stride_count) {
    if (!gm_so_is_enabled(vkd) || cmd == VK_NULL_HANDLE) return false;
    if (!vi || (vi->binding_count == 0u && vi->attr_count == 0u)) {
        vkd->vk.cmd_set_vertex_input(cmd, 0u, NULL, 0u, NULL);
        return true;
    }
    if (vi->binding_count > GM_SO_MAX_VTX_BINDINGS || vi->attr_count > GM_SO_MAX_VTX_ATTRS)
        return false;
    if (!vi->has_dynamic_stride) {
        vkd->vk.cmd_set_vertex_input(cmd, vi->binding_count, vi->bindings,
                                     vi->attr_count, vi->attrs);
        return true;
    }

    VkVertexInputBindingDescription2EXT patched[GM_SO_MAX_VTX_BINDINGS];
    memcpy(patched, vi->bindings, vi->binding_count * sizeof(patched[0]));
    const uint32_t max_stride = vkd->props.limits.maxVertexInputBindingStride;
    for (uint32_t i = 0u; i < vi->binding_count; ++i) {
        if (!vi->dynamic_stride[i]) continue;
        const uint32_t slot = vi->buffer_indices[i];
        const uint32_t st = (runtime_strides && slot < runtime_stride_count)
                                ? runtime_strides[slot] : 0u;
        if (max_stride && st > max_stride) return false;
        patched[i].stride = st;
    }
    vkd->vk.cmd_set_vertex_input(cmd, vi->binding_count, patched,
                                 vi->attr_count, vi->attrs);
    return true;
}

bool gm_so_cmd_emit_mandatory_state_ex(const gm_vk_device_t *vkd,
                                       VkCommandBuffer cmd,
                                       uint32_t vp_count,
                                       const VkViewport *vps,
                                       uint32_t sc_count,
                                       const VkRect2D *scs,
                                       bool rasterizer_discard,
                                       bool depth_bias_enable,
                                       VkSampleCountFlagBits samples,
                                       uint32_t sample_mask,
                                       bool alpha_to_one,
                                       bool logic_op_enable,
                                       const gm_so_vertex_input_t *vertex_input,
                                       const uint32_t *runtime_strides,
                                       uint32_t runtime_stride_count) {
    if (!gm_so_is_enabled(vkd) || cmd == VK_NULL_HANDLE) return false;
    if (vp_count == 0u || !vps || sc_count == 0u || !scs) return false;
    const VkSampleCountFlagBits smp = samples ? samples : VK_SAMPLE_COUNT_1_BIT;
    const VkSampleMask sm = sample_mask ? (VkSampleMask)sample_mask : (VkSampleMask)0xFFFFFFFFu;
    vkd->vk.cmd_set_viewport_with_count(cmd, vp_count, vps);
    vkd->vk.cmd_set_scissor_with_count(cmd, sc_count, scs);
    if (!gm_so_cmd_emit_vertex_input(vkd, cmd, vertex_input, runtime_strides, runtime_stride_count))
        return false;
    vkd->vk.cmd_set_rasterizer_discard_enable(cmd, rasterizer_discard ? VK_TRUE : VK_FALSE);
    vkd->vk.cmd_set_depth_bias_enable(cmd, depth_bias_enable ? VK_TRUE : VK_FALSE);
    if (vkd->cmd_set_depth_bounds_test_enable) {
        vkd->cmd_set_depth_bounds_test_enable(cmd, VK_FALSE);
    }
    if (vkd->cmd_set_line_width) {
        vkd->cmd_set_line_width(cmd, 1.0f);
    }
    vkd->vk.cmd_set_sample_mask(cmd, smp, &sm);
    if (vkd->feats.sample_locations && vkd->cmd_set_sample_locations_enable) {
        vkd->cmd_set_sample_locations_enable(cmd, VK_FALSE);
    }
    vkd->vk.cmd_set_alpha_to_one_enable(cmd, alpha_to_one ? VK_TRUE : VK_FALSE);
    vkd->vk.cmd_set_logic_op_enable(cmd, logic_op_enable ? VK_TRUE : VK_FALSE);
    return true;
}

bool gm_so_cmd_emit_mandatory_state(const gm_vk_device_t *vkd,
                                    VkCommandBuffer cmd,
                                    uint32_t vp_count,
                                    const VkViewport *vps,
                                    uint32_t sc_count,
                                    const VkRect2D *scs,
                                    bool rasterizer_discard,
                                    bool depth_bias_enable,
                                    VkSampleCountFlagBits samples,
                                    uint32_t sample_mask,
                                    bool alpha_to_one,
                                    bool logic_op_enable) {
    return gm_so_cmd_emit_mandatory_state_ex(vkd, cmd, vp_count, vps, sc_count, scs,
                                             rasterizer_discard, depth_bias_enable,
                                             samples, sample_mask, alpha_to_one,
                                             logic_op_enable, NULL, NULL, 0u);
}

/* ---- Complete EDS3 Dynamic-State Table with Bitmask Dirty-Tracking ---- */

void gm_eds3_reset(gm_eds3_state_t *st) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
    st->polygon_mode = VK_POLYGON_MODE_FILL;
    st->depth_clamp_enable = VK_FALSE;
    st->depth_clip_enable = VK_TRUE;
    st->color_attachment_count = 1u;
    for (uint32_t i = 0u; i < GM_EDS3_MAX_COLOR_ATTS; ++i) {
        st->color_blend_enable[i] = VK_FALSE;
        st->color_blend_eq[i] = (VkColorBlendEquationEXT){
            .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
            .dstColorBlendFactor = VK_BLEND_FACTOR_ZERO,
            .colorBlendOp        = VK_BLEND_OP_ADD,
            .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
            .dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
            .alphaBlendOp        = VK_BLEND_OP_ADD,
        };
        st->color_write_mask[i] = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                  VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    }
    st->rasterization_samples = VK_SAMPLE_COUNT_1_BIT;
    st->sample_mask[0] = 0xFFFFFFFFu;
    st->sample_mask[1] = 0xFFFFFFFFu;
    st->alpha_to_coverage_enable = VK_FALSE;
    st->dirty_mask = GM_EDS3_DIRTY_ALL;
    st->initialized = false;
}

void gm_eds3_set_polygon_mode(gm_eds3_state_t *st, VkPolygonMode mode) {
    if (!st) return;
    if (!st->initialized || st->polygon_mode != mode) {
        st->polygon_mode = mode;
        st->dirty_mask |= GM_EDS3_DIRTY_POLYGON_MODE;
    }
}

void gm_eds3_set_depth_clamp(gm_eds3_state_t *st, bool enable) {
    if (!st) return;
    VkBool32 v = enable ? VK_TRUE : VK_FALSE;
    if (!st->initialized || st->depth_clamp_enable != v) {
        st->depth_clamp_enable = v;
        st->dirty_mask |= GM_EDS3_DIRTY_DEPTH_CLAMP;
    }
}

void gm_eds3_set_depth_clip(gm_eds3_state_t *st, bool enable) {
    if (!st) return;
    VkBool32 v = enable ? VK_TRUE : VK_FALSE;
    if (!st->initialized || st->depth_clip_enable != v) {
        st->depth_clip_enable = v;
        st->dirty_mask |= GM_EDS3_DIRTY_DEPTH_CLIP;
    }
}

void gm_eds3_set_color_attachment_count(gm_eds3_state_t *st, uint32_t count) {
    if (!st) return;
    if (count > GM_EDS3_MAX_COLOR_ATTS) count = GM_EDS3_MAX_COLOR_ATTS;
    if (!st->initialized || st->color_attachment_count != count) {
        st->color_attachment_count = count;
        if (count > 0u) {
            st->dirty_mask |= GM_EDS3_DIRTY_COLOR_BLEND_EN |
                              GM_EDS3_DIRTY_COLOR_BLEND_EQ |
                              GM_EDS3_DIRTY_COLOR_WRITE_MASK;
        }
    }
}

void gm_eds3_set_color_blend_enable(gm_eds3_state_t *st, uint32_t att, bool enable) {
    if (!st || att >= GM_EDS3_MAX_COLOR_ATTS) return;
    VkBool32 v = enable ? VK_TRUE : VK_FALSE;
    if (!st->initialized || st->color_blend_enable[att] != v) {
        st->color_blend_enable[att] = v;
        st->dirty_mask |= GM_EDS3_DIRTY_COLOR_BLEND_EN;
    }
}

void gm_eds3_set_color_blend_equation(gm_eds3_state_t *st, uint32_t att,
                                      const VkColorBlendEquationEXT *eq) {
    if (!st || !eq || att >= GM_EDS3_MAX_COLOR_ATTS) return;
    if (!st->initialized || memcmp(&st->color_blend_eq[att], eq, sizeof(*eq)) != 0) {
        st->color_blend_eq[att] = *eq;
        st->dirty_mask |= GM_EDS3_DIRTY_COLOR_BLEND_EQ;
    }
}

void gm_eds3_set_color_write_mask(gm_eds3_state_t *st, uint32_t att,
                                  VkColorComponentFlags mask) {
    if (!st || att >= GM_EDS3_MAX_COLOR_ATTS) return;
    if (!st->initialized || st->color_write_mask[att] != mask) {
        st->color_write_mask[att] = mask;
        st->dirty_mask |= GM_EDS3_DIRTY_COLOR_WRITE_MASK;
    }
}

void gm_eds3_set_rasterization_samples(gm_eds3_state_t *st, VkSampleCountFlagBits samples) {
    if (!st) return;
    if (!st->initialized || st->rasterization_samples != samples) {
        st->rasterization_samples = samples;
        st->dirty_mask |= GM_EDS3_DIRTY_RAST_SAMPLES | GM_EDS3_DIRTY_SAMPLE_MASK;
    }
}

void gm_eds3_set_sample_mask(gm_eds3_state_t *st, uint32_t mask0, uint32_t mask1) {
    if (!st) return;
    if (!st->initialized || st->sample_mask[0] != mask0 || st->sample_mask[1] != mask1) {
        st->sample_mask[0] = mask0;
        st->sample_mask[1] = mask1;
        st->dirty_mask |= GM_EDS3_DIRTY_SAMPLE_MASK;
    }
}

void gm_eds3_set_alpha_to_coverage(gm_eds3_state_t *st, bool enable) {
    if (!st) return;
    VkBool32 v = enable ? VK_TRUE : VK_FALSE;
    if (!st->initialized || st->alpha_to_coverage_enable != v) {
        st->alpha_to_coverage_enable = v;
        st->dirty_mask |= GM_EDS3_DIRTY_ALPHA_TO_COVERAGE;
    }
}

void gm_eds3_sync_from_pipeline(gm_eds3_state_t *st,
                                uint32_t pass_color_count,
                                uint32_t pso_color_count,
                                const VkPipelineColorBlendAttachmentState *pso_blends,
                                VkSampleCountFlagBits samples,
                                uint32_t sample_mask,
                                bool alpha_to_coverage) {
    if (!st) return;
    uint32_t nca = (pass_color_count > pso_color_count) ? pass_color_count : pso_color_count;
    if (nca == 0u) nca = 1u;
    if (nca > GM_EDS3_MAX_COLOR_ATTS) nca = GM_EDS3_MAX_COLOR_ATTS;
    gm_eds3_set_color_attachment_count(st, nca);
    static const VkColorBlendEquationEXT kIdentityEq = {
        .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstColorBlendFactor = VK_BLEND_FACTOR_ZERO,
        .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
        .alphaBlendOp = VK_BLEND_OP_ADD,
    };
    for (uint32_t i = 0u; i < nca; ++i) {
        if (pso_blends != NULL && i < pso_color_count) {
            const VkPipelineColorBlendAttachmentState *b = &pso_blends[i];
            gm_eds3_set_color_blend_enable(st, i, b->blendEnable != VK_FALSE);
            VkColorBlendEquationEXT eq = {
                .srcColorBlendFactor = b->srcColorBlendFactor,
                .dstColorBlendFactor = b->dstColorBlendFactor,
                .colorBlendOp = b->colorBlendOp,
                .srcAlphaBlendFactor = b->srcAlphaBlendFactor,
                .dstAlphaBlendFactor = b->dstAlphaBlendFactor,
                .alphaBlendOp = b->alphaBlendOp,
            };
            gm_eds3_set_color_blend_equation(st, i, &eq);
            gm_eds3_set_color_write_mask(st, i, b->colorWriteMask);
        } else {
            gm_eds3_set_color_blend_enable(st, i, false);
            gm_eds3_set_color_blend_equation(st, i, &kIdentityEq);
            gm_eds3_set_color_write_mask(st, i, 0u);
        }
    }
    gm_eds3_set_rasterization_samples(st, samples ? samples : VK_SAMPLE_COUNT_1_BIT);
    gm_eds3_set_sample_mask(st, sample_mask, 0xFFFFFFFFu);
    gm_eds3_set_alpha_to_coverage(st, alpha_to_coverage);
}

uint32_t gm_eds3_flush(const gm_vk_device_t *vkd, VkCommandBuffer cmd, gm_eds3_state_t *st) {
    if (!gm_eds3_is_enabled(vkd) || cmd == VK_NULL_HANDLE || !st) return 0u;

    uint32_t emitted = 0u;
    uint32_t elided = 0u;
    const uint32_t att_cnt = st->color_attachment_count;

    if (st->dirty_mask & GM_EDS3_DIRTY_POLYGON_MODE) {
        if (vkd->vk.cmd_set_polygon_mode) {
            vkd->vk.cmd_set_polygon_mode(cmd, st->polygon_mode);
            emitted++;
        }
    } else {
        elided++;
    }

    if (st->dirty_mask & GM_EDS3_DIRTY_DEPTH_CLAMP) {
        if (vkd->vk.cmd_set_depth_clamp_enable) {
            vkd->vk.cmd_set_depth_clamp_enable(cmd, st->depth_clamp_enable);
            emitted++;
        }
    } else {
        elided++;
    }

    if (st->dirty_mask & GM_EDS3_DIRTY_DEPTH_CLIP) {
        if (vkd->feats.eds3_depth_clip_enable) {
            if (vkd->vk.cmd_set_depth_clip_enable) {
                vkd->vk.cmd_set_depth_clip_enable(cmd, st->depth_clip_enable);
                emitted++;
            }
        } else {
            elided++;
        }
    } else {
        elided++;
    }

    if (st->dirty_mask & GM_EDS3_DIRTY_COLOR_BLEND_EN) {
        if (att_cnt > 0u && vkd->vk.cmd_set_color_blend_enable) {
            vkd->vk.cmd_set_color_blend_enable(cmd, 0u, att_cnt, st->color_blend_enable);
            emitted++;
        }
    } else {
        elided++;
    }

    if (st->dirty_mask & GM_EDS3_DIRTY_COLOR_BLEND_EQ) {
        if (att_cnt > 0u && vkd->vk.cmd_set_color_blend_equation) {
            vkd->vk.cmd_set_color_blend_equation(cmd, 0u, att_cnt, st->color_blend_eq);
            emitted++;
        }
    } else {
        elided++;
    }

    if (st->dirty_mask & GM_EDS3_DIRTY_COLOR_WRITE_MASK) {
        if (att_cnt > 0u && vkd->vk.cmd_set_color_write_mask) {
            vkd->vk.cmd_set_color_write_mask(cmd, 0u, att_cnt, st->color_write_mask);
            emitted++;
        }
    } else {
        elided++;
    }

    if (st->dirty_mask & GM_EDS3_DIRTY_RAST_SAMPLES) {
        if (vkd->vk.cmd_set_rasterization_samples) {
            vkd->vk.cmd_set_rasterization_samples(cmd, st->rasterization_samples);
            emitted++;
        }
    } else {
        elided++;
    }

    if (st->dirty_mask & GM_EDS3_DIRTY_SAMPLE_MASK) {
        if (vkd->vk.cmd_set_sample_mask) {
            vkd->vk.cmd_set_sample_mask(cmd, st->rasterization_samples, st->sample_mask);
            emitted++;
        }
    } else {
        elided++;
    }

    if (st->dirty_mask & GM_EDS3_DIRTY_ALPHA_TO_COVERAGE) {
        if (vkd->vk.cmd_set_alpha_to_coverage_enable) {
            vkd->vk.cmd_set_alpha_to_coverage_enable(cmd, st->alpha_to_coverage_enable);
            emitted++;
        }
    } else {
        elided++;
    }

    st->dirty_mask = 0u;
    st->initialized = true;
    st->cmds_emitted += emitted;
    st->cmds_elided += elided;
    return emitted;
}
