/*
 * gm_draw_dirty.c - Per-encoder hot-draw dynamic-state & Set-1 bindless descriptor
 * dirty tracker implementation.
 */
#include "gm_draw_dirty.h"

void gm_draw_dirty_init(gm_draw_dirty_t *dd) {
    if (!dd) return;
    memset(dd, 0, sizeof(*dd));
    dd->dirty = GM_DD_ALL;
    dd->cull_mode = VK_CULL_MODE_NONE;
    dd->front_face = VK_FRONT_FACE_CLOCKWISE;
    dd->polygon_mode = VK_POLYGON_MODE_FILL;
    dd->depth_clamp = VK_FALSE;
    dd->depth_clip = VK_TRUE;
    dd->viewport_count = 1u;
    dd->scissor_count = 1u;
    dd->topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    dd->prim_restart = VK_FALSE;
    dd->logic_op = VK_LOGIC_OP_COPY;
    dd->provoking_vertex_mode = VK_PROVOKING_VERTEX_MODE_FIRST_VERTEX_EXT;
    dd->sample_mask_samples = VK_SAMPLE_COUNT_1_BIT;
    dd->sample_mask_val = 0xFFFFFFFFu;
}

void gm_draw_dirty_on_pass_begin(gm_draw_dirty_t *dd) {
    if (!dd) return;
    dd->dirty = GM_DD_ALL;
    dd->set1_bound = false;
    dd->bound_set1 = VK_NULL_HANDLE;
    dd->bound_set1_layout = VK_NULL_HANDLE;
    dd->ds_emitted = false;
    dd->topo_emitted = false;
    dd->logic_op_emitted = false;
    dd->provoking_vertex_emitted = false;
    dd->sample_mask_emitted = false;
}

void gm_draw_dirty_on_subcb_rollover(gm_draw_dirty_t *dd) {
    if (!dd) return;
    gm_draw_dirty_on_pass_begin(dd);
    dd->cur_pipe = VK_NULL_HANDLE;
    dd->cur_layout = VK_NULL_HANDLE;
}

void gm_draw_dirty_on_pipeline_switch(gm_draw_dirty_t *dd, VkPipeline pipe, VkPipelineLayout layout) {
    if (!dd) return;
    if (pipe != dd->cur_pipe) {
        dd->cur_pipe = pipe;
        dd->dirty |= GM_DD_ALL_DYN;
        dd->ds_emitted = false;
        dd->topo_emitted = false;
        dd->logic_op_emitted = false;
        dd->provoking_vertex_emitted = false;
        dd->sample_mask_emitted = false;
    }
    if (layout != dd->cur_layout) {
        dd->cur_layout = layout;
        if (!dd->set1_bound || dd->bound_set1_layout != layout) {
            dd->set1_bound = false;
            dd->bound_set1_layout = VK_NULL_HANDLE;
            dd->dirty |= GM_DD_SET1;
        }
    }
}

void gm_draw_dirty_set_viewports(gm_draw_dirty_t *dd, const VkViewport *vps, uint32_t count) {
    if (!dd || !vps || count == 0u) return;
    if (count > GM_DD_MAX_VIEWPORTS) count = GM_DD_MAX_VIEWPORTS;
    if (!(dd->dirty & GM_DD_VIEWPORT) &&
        dd->viewport_count == count &&
        memcmp(dd->viewports, vps, count * sizeof(*vps)) == 0) {
        return;
    }
    dd->viewport_count = count;
    memcpy(dd->viewports, vps, count * sizeof(*vps));
    dd->dirty |= GM_DD_VIEWPORT;
}

void gm_draw_dirty_set_scissors(gm_draw_dirty_t *dd, const VkRect2D *scs, uint32_t count) {
    if (!dd || !scs || count == 0u) return;
    if (count > GM_DD_MAX_SCISSORS) count = GM_DD_MAX_SCISSORS;
    if (!(dd->dirty & GM_DD_SCISSOR) &&
        dd->scissor_count == count &&
        memcmp(dd->scissors, scs, count * sizeof(*scs)) == 0) {
        return;
    }
    dd->scissor_count = count;
    memcpy(dd->scissors, scs, count * sizeof(*scs));
    dd->dirty |= GM_DD_SCISSOR;
}

void gm_draw_dirty_set_cull_mode(gm_draw_dirty_t *dd, VkCullModeFlags cull) {
    if (!dd) return;
    if (!(dd->dirty & GM_DD_CULL_FRONT) && dd->cull_mode == cull) return;
    dd->cull_mode = cull;
    dd->dirty |= GM_DD_CULL_FRONT;
}

void gm_draw_dirty_set_front_face(gm_draw_dirty_t *dd, VkFrontFace front) {
    if (!dd) return;
    if (!(dd->dirty & GM_DD_CULL_FRONT) && dd->front_face == front) return;
    dd->front_face = front;
    dd->dirty |= GM_DD_CULL_FRONT;
}

void gm_draw_dirty_set_polygon_mode(gm_draw_dirty_t *dd, VkPolygonMode mode) {
    if (!dd) return;
    if (!(dd->dirty & GM_DD_POLY_CLAMP) && dd->polygon_mode == mode) return;
    dd->polygon_mode = mode;
    dd->dirty |= GM_DD_POLY_CLAMP;
}

void gm_draw_dirty_set_depth_clamp(gm_draw_dirty_t *dd, VkBool32 clamp) {
    if (!dd) return;
    VkBool32 norm = clamp ? VK_TRUE : VK_FALSE;
    if (!(dd->dirty & GM_DD_POLY_CLAMP) && dd->depth_clamp == norm) return;
    dd->depth_clamp = norm;
    dd->dirty |= GM_DD_POLY_CLAMP;
}

void gm_draw_dirty_set_depth_clip(gm_draw_dirty_t *dd, VkBool32 clip) {
    if (!dd) return;
    VkBool32 norm = clip ? VK_TRUE : VK_FALSE;
    if (!(dd->dirty & GM_DD_DEPTH_CLIP) && dd->depth_clip == norm) return;
    dd->depth_clip = norm;
    dd->dirty |= GM_DD_DEPTH_CLIP;
}

void gm_draw_dirty_set_depth_bias(gm_draw_dirty_t *dd, float constant, float clamp, float slope) {
    if (!dd) return;
    float next[3] = { constant, clamp, slope };
    if (!(dd->dirty & GM_DD_DEPTH_BIAS) && memcmp(dd->depth_bias, next, sizeof(next)) == 0)
        return;
    memcpy(dd->depth_bias, next, sizeof(next));
    dd->dirty |= GM_DD_DEPTH_BIAS;
}

void gm_draw_dirty_set_blend_constants(gm_draw_dirty_t *dd, const float rgba[4]) {
    if (!dd || !rgba) return;
    if (!(dd->dirty & GM_DD_BLEND_CONST) && memcmp(dd->blend_constants, rgba, sizeof(dd->blend_constants)) == 0)
        return;
    memcpy(dd->blend_constants, rgba, sizeof(dd->blend_constants));
    dd->dirty |= GM_DD_BLEND_CONST;
}

void gm_draw_dirty_set_stencil_ref(gm_draw_dirty_t *dd, uint32_t front_ref, uint32_t back_ref) {
    if (!dd) return;
    if (!(dd->dirty & GM_DD_STENCIL_REF) &&
        dd->stencil_ref[0] == front_ref && dd->stencil_ref[1] == back_ref) {
        return;
    }
    dd->stencil_ref[0] = front_ref;
    dd->stencil_ref[1] = back_ref;
    dd->dirty |= GM_DD_STENCIL_REF;
}

void gm_draw_dirty_set_depth_stencil(gm_draw_dirty_t *dd, const gm_depth_stencil_state_t *ds_or_null) {
    if (!dd) return;
    if (!ds_or_null) {
        if (dd->ds_emitted && !(dd->dirty & GM_DD_DEPTH_STENCIL) && !dd->has_ds_state) return;
        dd->has_ds_state = false;
        memset(&dd->ds_state, 0, sizeof(dd->ds_state));
        dd->dirty |= GM_DD_DEPTH_STENCIL;
        return;
    }
    if (dd->ds_emitted && !(dd->dirty & GM_DD_DEPTH_STENCIL) &&
        dd->has_ds_state && memcmp(&dd->ds_state, ds_or_null, sizeof(dd->ds_state)) == 0) {
        return;
    }
    dd->has_ds_state = true;
    dd->ds_state = *ds_or_null;
    dd->dirty |= GM_DD_DEPTH_STENCIL;
}

void gm_draw_dirty_set_topology(gm_draw_dirty_t *dd, VkPrimitiveTopology topo) {
    if (!dd) return;
    VkBool32 restart = dd->prim_restart_override
        ? (dd->prim_restart_user ? VK_TRUE : VK_FALSE)
        : ((topo == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP ||
            topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP) ? VK_TRUE : VK_FALSE);
    if (dd->topo_emitted && !(dd->dirty & GM_DD_TOPOLOGY) &&
        dd->topology == topo && dd->prim_restart == restart) {
        return;
    }
    dd->topology = topo;
    dd->prim_restart = restart;
    dd->dirty |= GM_DD_TOPOLOGY;
}

void gm_draw_dirty_set_primitive_restart(gm_draw_dirty_t *dd, bool enabled, bool override_on) {
    if (!dd) return;
    VkBool32 restart = override_on
        ? (enabled ? VK_TRUE : VK_FALSE)
        : ((dd->topology == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP ||
            dd->topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP) ? VK_TRUE : VK_FALSE);
    if (dd->topo_emitted && !(dd->dirty & GM_DD_TOPOLOGY) &&
        dd->prim_restart_override == override_on &&
        dd->prim_restart_user == enabled &&
        dd->prim_restart == restart) {
        return;
    }
    dd->prim_restart_override = override_on;
    dd->prim_restart_user = enabled;
    dd->prim_restart = restart;
    dd->dirty |= GM_DD_TOPOLOGY;
}

void gm_draw_dirty_set_logic_op(gm_draw_dirty_t *dd, bool enable, VkLogicOp op, bool active) {
    if (!dd) return;
    VkBool32 en = enable ? VK_TRUE : VK_FALSE;
    if (dd->logic_op_emitted && !(dd->dirty & GM_DD_LOGIC_OP) &&
        dd->logic_op_active == active &&
        dd->logic_op_enable == en &&
        dd->logic_op == op) {
        return;
    }
    dd->logic_op_active = active;
    dd->logic_op_enable = en;
    dd->logic_op = op;
    dd->dirty |= GM_DD_LOGIC_OP;
}

void gm_draw_dirty_set_provoking_vertex(gm_draw_dirty_t *dd, VkProvokingVertexModeEXT mode, bool active) {
    if (!dd) return;
    if (dd->provoking_vertex_emitted && !(dd->dirty & GM_DD_PROVOKING_VTX) &&
        dd->provoking_vertex_active == active &&
        dd->provoking_vertex_mode == mode) {
        return;
    }
    dd->provoking_vertex_active = active;
    dd->provoking_vertex_mode = mode;
    dd->dirty |= GM_DD_PROVOKING_VTX;
}

void gm_draw_dirty_set_sample_mask(gm_draw_dirty_t *dd, VkSampleCountFlagBits samples,
                                     uint32_t mask, bool active) {
    if (!dd) return;
    VkSampleCountFlagBits s = samples ? samples : VK_SAMPLE_COUNT_1_BIT;
    if (dd->sample_mask_emitted && !(dd->dirty & GM_DD_SAMPLE_MASK) &&
        dd->sample_mask_active == active &&
        dd->sample_mask_samples == s &&
        dd->sample_mask_val == mask) {
        return;
    }
    dd->sample_mask_active = active;
    dd->sample_mask_samples = s;
    dd->sample_mask_val = mask;
    dd->dirty |= GM_DD_SAMPLE_MASK;
}

uint32_t gm_draw_dirty_flush(gm_draw_dirty_t *dd,
                             const gm_vk_dispatch_t *vk,
                             const gm_draw_dyn_procs_t *ext,
                             VkCommandBuffer cmd) {
    if (!dd || !vk || cmd == VK_NULL_HANDLE) return 0u;
    uint32_t d = dd->dirty & GM_DD_ALL_DYN;
    if (d == 0u) {
        dd->vk_dyn_elided++;
        return 0u;
    }

    uint32_t emitted = 0u;

    if (d & GM_DD_VIEWPORT) {
        if (vk->cmd_set_viewport && dd->viewport_count > 0u) {
            vk->cmd_set_viewport(cmd, 0u, dd->viewport_count, dd->viewports);
            emitted++;
        }
    }
    if (d & GM_DD_SCISSOR) {
        if (vk->cmd_set_scissor && dd->scissor_count > 0u) {
            vk->cmd_set_scissor(cmd, 0u, dd->scissor_count, dd->scissors);
            emitted++;
        }
    }
    if (d & GM_DD_CULL_FRONT) {
        PFN_vkCmdSetCullMode cull_fn = (ext && ext->cmd_set_cull_mode) ? ext->cmd_set_cull_mode : vk->cmd_set_cull_mode;
        PFN_vkCmdSetFrontFace front_fn = (ext && ext->cmd_set_front_face) ? ext->cmd_set_front_face : vk->cmd_set_front_face;
        if (cull_fn) {
            cull_fn(cmd, dd->cull_mode);
            emitted++;
        }
        if (front_fn) {
            front_fn(cmd, dd->front_face);
            emitted++;
        }
    }
    if (d & GM_DD_POLY_CLAMP) {
        if (ext && ext->cmd_set_polygon_mode) {
            ext->cmd_set_polygon_mode(cmd, dd->polygon_mode);
            emitted++;
        }
        if (ext && ext->cmd_set_depth_clamp_enable) {
            ext->cmd_set_depth_clamp_enable(cmd, dd->depth_clamp);
            emitted++;
        }
    }
    if (d & GM_DD_DEPTH_CLIP) {
        if (ext) {
            if (ext->cmd_set_depth_clip_enable) {
                ext->cmd_set_depth_clip_enable(cmd, dd->depth_clip);
                emitted++;
            }
        } else if (vk->cmd_set_depth_clip_enable) {
            vk->cmd_set_depth_clip_enable(cmd, dd->depth_clip);
            emitted++;
        }
    }
    if (d & GM_DD_DEPTH_BIAS) {
        if (vk->cmd_set_depth_bias) {
            vk->cmd_set_depth_bias(cmd, dd->depth_bias[0], dd->depth_bias[1], dd->depth_bias[2]);
            emitted++;
        }
    }
    if (d & GM_DD_BLEND_CONST) {
        if (vk->cmd_set_blend_constants) {
            vk->cmd_set_blend_constants(cmd, dd->blend_constants);
            emitted++;
        }
    }
    if (d & GM_DD_STENCIL_REF) {
        if (vk->cmd_set_stencil_reference) {
            if (dd->stencil_ref[0] == dd->stencil_ref[1]) {
                vk->cmd_set_stencil_reference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, dd->stencil_ref[0]);
                emitted++;
            } else {
                vk->cmd_set_stencil_reference(cmd, VK_STENCIL_FACE_FRONT_BIT, dd->stencil_ref[0]);
                vk->cmd_set_stencil_reference(cmd, VK_STENCIL_FACE_BACK_BIT, dd->stencil_ref[1]);
                emitted += 2u;
            }
        }
    }
    if (d & GM_DD_DEPTH_STENCIL) {
        if (dd->has_ds_state) {
            const gm_depth_stencil_state_t *st = &dd->ds_state;
            if (ext && ext->cmd_set_depth_test_enable) {
                ext->cmd_set_depth_test_enable(cmd, st->depth_test_enable ? VK_TRUE : VK_FALSE);
                emitted++;
            }
            if (ext && ext->cmd_set_depth_write_enable) {
                ext->cmd_set_depth_write_enable(cmd, st->depth_write_enable ? VK_TRUE : VK_FALSE);
                emitted++;
            }
            if (ext && ext->cmd_set_depth_compare_op) {
                ext->cmd_set_depth_compare_op(cmd, st->depth_compare_op);
                emitted++;
            }
            if (ext && ext->cmd_set_stencil_test_enable) {
                ext->cmd_set_stencil_test_enable(cmd, st->stencil_test_enable ? VK_TRUE : VK_FALSE);
                emitted++;
            }
            if (ext && ext->cmd_set_stencil_op) {
                ext->cmd_set_stencil_op(cmd, VK_STENCIL_FACE_FRONT_BIT,
                                        st->front.failOp, st->front.passOp,
                                        st->front.depthFailOp, st->front.compareOp);
                ext->cmd_set_stencil_op(cmd, VK_STENCIL_FACE_BACK_BIT,
                                        st->back.failOp, st->back.passOp,
                                        st->back.depthFailOp, st->back.compareOp);
                emitted += 2u;
            }
            if (vk->cmd_set_stencil_compare_mask && vk->cmd_set_stencil_write_mask) {
                vk->cmd_set_stencil_compare_mask(cmd, VK_STENCIL_FACE_FRONT_BIT, st->front.compareMask);
                vk->cmd_set_stencil_compare_mask(cmd, VK_STENCIL_FACE_BACK_BIT, st->back.compareMask);
                vk->cmd_set_stencil_write_mask(cmd, VK_STENCIL_FACE_FRONT_BIT, st->front.writeMask);
                vk->cmd_set_stencil_write_mask(cmd, VK_STENCIL_FACE_BACK_BIT, st->back.writeMask);
                emitted += 4u;
            }
        } else {
            if (ext && ext->cmd_set_depth_test_enable) {
                ext->cmd_set_depth_test_enable(cmd, VK_FALSE);
                emitted++;
            }
            if (ext && ext->cmd_set_depth_write_enable) {
                ext->cmd_set_depth_write_enable(cmd, VK_FALSE);
                emitted++;
            }
            if (ext && ext->cmd_set_depth_compare_op) {
                ext->cmd_set_depth_compare_op(cmd, VK_COMPARE_OP_ALWAYS);
                emitted++;
            }
            if (ext && ext->cmd_set_stencil_test_enable) {
                ext->cmd_set_stencil_test_enable(cmd, VK_FALSE);
                emitted++;
            }
            if (ext && ext->cmd_set_stencil_op) {
                ext->cmd_set_stencil_op(cmd, VK_STENCIL_FACE_FRONT_AND_BACK,
                                        VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP,
                                        VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS);
                emitted++;
            }
        }
        dd->ds_emitted = true;
    }
    if (d & GM_DD_TOPOLOGY) {
        if (ext && ext->cmd_set_primitive_topology) {
            ext->cmd_set_primitive_topology(cmd, dd->topology);
            emitted++;
        }
        if (ext && ext->cmd_set_primitive_restart_enable) {
            ext->cmd_set_primitive_restart_enable(cmd, dd->prim_restart);
            emitted++;
        }
        dd->topo_emitted = true;
    }
    if ((d & GM_DD_LOGIC_OP) && dd->logic_op_active) {
        if (ext && ext->cmd_set_logic_op_enable) {
            ext->cmd_set_logic_op_enable(cmd, dd->logic_op_enable);
            emitted++;
        }
        if (dd->logic_op_enable && ext && ext->cmd_set_logic_op) {
            ext->cmd_set_logic_op(cmd, dd->logic_op);
            emitted++;
        }
        dd->logic_op_emitted = true;
    }
    if ((d & GM_DD_PROVOKING_VTX) && dd->provoking_vertex_active) {
        if (ext && ext->cmd_set_provoking_vertex_mode) {
            ext->cmd_set_provoking_vertex_mode(cmd, dd->provoking_vertex_mode);
            emitted++;
        }
        dd->provoking_vertex_emitted = true;
    }
    if ((d & GM_DD_SAMPLE_MASK) && dd->sample_mask_active) {
        if (ext && ext->cmd_set_sample_mask) {
            VkSampleMask sm = (VkSampleMask)dd->sample_mask_val;
            ext->cmd_set_sample_mask(cmd, dd->sample_mask_samples ?: VK_SAMPLE_COUNT_1_BIT, &sm);
            emitted++;
        }
        dd->sample_mask_emitted = true;
    }

    dd->dirty &= ~GM_DD_ALL_DYN;
    dd->vk_dyn_emitted += emitted;
    return emitted;
}

bool gm_draw_dirty_bind_set1(gm_draw_dirty_t *dd,
                             const gm_vk_dispatch_t *vk,
                             VkCommandBuffer cmd,
                             VkPipelineBindPoint bp,
                             VkPipelineLayout layout,
                             VkDescriptorSet set1) {
    if (!vk || cmd == VK_NULL_HANDLE || layout == VK_NULL_HANDLE || set1 == VK_NULL_HANDLE)
        return false;
    if (dd && dd->set1_bound && !(dd->dirty & GM_DD_SET1) &&
        dd->bound_set1 == set1 && dd->bound_set1_layout == layout) {
        dd->set1_elided++;
        return false;
    }
    if (!vk->cmd_bind_descriptor_sets) return false;
    vk->cmd_bind_descriptor_sets(cmd, bp, layout, 1u, 1u, &set1, 0u, NULL);
    if (dd) {
        dd->bound_set1 = set1;
        dd->bound_set1_layout = layout;
        dd->set1_bound = true;
        dd->dirty &= ~GM_DD_SET1;
        dd->set1_emitted++;
    }
    return true;
}
