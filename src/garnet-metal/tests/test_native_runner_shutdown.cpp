/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * ASan+UBSan regression test for NativeComputeRunner and NativeGfxRunner
 * partial-init teardown, dangling ac_drm_device_initialize failure pointer
 * (Mesa ac_linux_drm.c:142/177), glsl_type_singleton refcount balance, and
 * repeated/double shutdown() safety.
 *
 * Compiled with -DHAVE_AMDGPU_DARWIN=1 against the REAL production
 * gm_native_compute_runner.cpp and gm_native_gfx_runner.cpp using minimal
 * deterministic DRM/Mesa fault-injection stubs.
 */
#include "runner_shutdown_stubs/stubs_core.h"

#include "native/gm_native_compute_runner.h"
#include "native/gm_native_gfx_runner.h"
#include "native/gm_native_mem.h"
#include "native/gm_native_surface.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool cond, const char *label) {
    if (cond) {
        ++g_pass;
        std::printf("[PASS] %s\n", label);
    } else {
        ++g_fail;
        std::fprintf(stderr, "[FAIL] %s\n", label);
    }
}

enum class VaFault { None, NoMemory, NoHandle, Zero, Misaligned, Noncanonical, Overflow, LateError };

struct FaultState {
    bool supports_prt = false;
    VaFault va_fault = VaFault::None;
    int fail_dev_init_rc = 0;
    bool dev_init_leave_dangling = false;
    bool dev_init_return_null = false;
    bool fail_query_gpu_info = false;
    enum amd_gfx_level gfx_level = GFX12;
    int fail_ctx_create_rc = 0;
    int fail_bo_alloc_at = -1; /* 0-based index */
    int fail_bo_map_at = -1;

    int glsl_refs = 0;
    int live_devs = 0;
    int deinit_calls = 0;
    int live_ctxs = 0;
    int bo_alloc_seq = 0;
    int live_bos = 0;
    int live_vas = 0;
    int live_maps = 0;
    int live_cpu_maps = 0;
    int bad_deinit_dangling = 0;
    bool submit_ok = false;
    uint64_t next_submit_seq = 0x1000ull;
    uint64_t gpu_completed_seq = 0ull;
    uint64_t last_submitted_seq = 0ull;
    int parsed_scratch_submits = 0;
    std::vector<uint64_t> parsed_timestamp_vas;
    bool parsed_timestamp_all_valid = true;
    int uaf_violations = 0;
    bool supports_gfx12_dcc = true;
    uint64_t peek_compute_seq = 0ull;
    uint64_t peek_gfx_seq = 0ull;
    uint64_t peek_sdma_sentinel = 0ull;
    uint64_t last_bo_alloc_flags = 0ull;
    uint64_t last_bo_alloc_align = 0ull;
    void *last_userptr_cpu = nullptr;
    uint64_t last_userptr_size = 0ull;

    void reset_scenario() {
        supports_prt = false;
        va_fault = VaFault::None;
        fail_dev_init_rc = 0;
        dev_init_leave_dangling = false;
        dev_init_return_null = false;
        fail_query_gpu_info = false;
        gfx_level = GFX12;
        fail_ctx_create_rc = 0;
        fail_bo_alloc_at = -1;
        fail_bo_map_at = -1;
        bo_alloc_seq = 0;
        submit_ok = false;
        next_submit_seq = 0x1000ull;
        gpu_completed_seq = 0ull;
        last_submitted_seq = 0ull;
        parsed_scratch_submits = 0;
        parsed_timestamp_vas.clear();
        parsed_timestamp_all_valid = true;
        uaf_violations = 0;
        supports_gfx12_dcc = true;
        peek_compute_seq = 0ull;
        peek_gfx_seq = 0ull;
        peek_sdma_sentinel = 0ull;
        last_bo_alloc_flags = 0ull;
        last_bo_alloc_align = 0ull;
        last_userptr_cpu = nullptr;
        last_userptr_size = 0ull;
    }

    bool all_balanced() const {
        return glsl_refs == 0 && live_devs == 0 && live_ctxs == 0 &&
               live_bos == 0 && live_vas == 0 && live_maps == 0 &&
               live_cpu_maps == 0 && bad_deinit_dangling == 0;
    }
} g_fault;

struct FakeBo {
    uint64_t size = 0;
    void *cpu = nullptr;
    uint32_t kms = 0;
    uint64_t mapped_va = 0;
    uint64_t mapped_size = 0;
    bool mapped = false;
};

struct FakeVa {
    uint64_t va = 0;
    uint64_t size = 0;
};

struct InFlightSubmission {
    uint64_t seq = 0;
    uint64_t scratch_va = 0;
};

uint64_t g_next_va = 0x10000000ull;
uint32_t g_next_kms = 100u;
std::unordered_map<uint32_t, FakeBo *> g_kms_to_bo;
std::vector<InFlightSubmission> g_inflight_submissions;

void check_inflight_scratch_freed(const char *what, uint64_t base, uint64_t size) {
    if (size == 0ull)
        return;
    for (const auto &sub : g_inflight_submissions) {
        if (sub.scratch_va == 0ull || sub.seq <= g_fault.gpu_completed_seq)
            continue;
        if (sub.scratch_va >= base && sub.scratch_va - base < size) {
            ++g_fault.uaf_violations;
            std::fprintf(stderr,
                         "[UAF] %s released BO holding scratch VA 0x%llx while seq "
                         "0x%llx was still in flight\n",
                         what, (unsigned long long)sub.scratch_va,
                         (unsigned long long)sub.seq);
        }
    }
}

bool fake_mem_alloc(void *, uint64_t size, uint64_t align, gm::native::MemDomain, uint64_t vm_flags,
                    bool cpu_map, gm::native::NativeBo *out_bo, std::string *out_error) {
    const int idx = g_fault.bo_alloc_seq++;
    if (g_fault.fail_bo_alloc_at == idx) {
        if (out_error) *out_error = "injected pool bo alloc failure";
        return false;
    }
    auto *fb = new FakeBo{};
    fb->size = size ? size : 4096ull;
    fb->kms = g_next_kms++;
    ++g_fault.live_bos;
    ++g_fault.live_vas;
    ++g_fault.live_maps;
    if (cpu_map) {
        fb->cpu = std::calloc(1, static_cast<size_t>(fb->size));
        ++g_fault.live_cpu_maps;
    }
    *out_bo = {};
    out_bo->gpu_va = g_next_va;
    g_next_va += (fb->size + 0xFFFFull) & ~0xFFFFull;
    out_bo->size = fb->size;
    out_bo->cpu = fb->cpu;
    out_bo->kms_handle = fb->kms;
    out_bo->bo_opaque = fb;
    out_bo->va_opaque = fb;
    if (vm_flags & gm::native::kVmFlagGfx12Dcc) {
        g_fault.last_bo_alloc_flags = AMDGPU_GEM_CREATE_NO_CPU_ACCESS | AMDGPU_GEM_CREATE_GFX12_DCC;
        g_fault.last_bo_alloc_align = align;
        out_bo->has_gfx12_dcc = true;
    } else {
        out_bo->has_gfx12_dcc = false;
    }
    return true;
}

void fake_mem_free(void *, gm::native::NativeBo *bo) {
    auto *fb = static_cast<FakeBo *>(bo->bo_opaque);
    if (!fb) {
        *bo = {};
        return;
    }
    if (fb->cpu) {
        std::free(fb->cpu);
        --g_fault.live_cpu_maps;
    }
    --g_fault.live_maps;
    --g_fault.live_vas;
    --g_fault.live_bos;
    delete fb;
    *bo = {};
}

} // namespace

extern "C" {

void glsl_type_singleton_init_or_ref(void) {
    ++g_fault.glsl_refs;
}

void glsl_type_singleton_decref(void) {
    if (g_fault.glsl_refs <= 0) {
        ++g_fail;
        std::fprintf(stderr, "[FAIL] glsl_type_singleton_decref underflow!\n");
        return;
    }
    --g_fault.glsl_refs;
}

void ralloc_free(void *ptr) {
    std::free(ptr);
}

int ac_drm_device_initialize(int, bool, uint32_t *maj, uint32_t *min,
                             struct ac_drm_device **dev) {
    if (maj) *maj = 3u;
    if (min) *min = 60u;
    if (g_fault.fail_dev_init_rc != 0) {
        if (g_fault.dev_init_leave_dangling) {
            /* Reproduce exact Mesa ac_linux_drm.c:142/177 bug: free(*dev) without *dev = NULL. */
            auto *d = static_cast<struct ac_drm_device *>(std::malloc(sizeof(struct ac_drm_device)));
            d->tag = 0xDEAD;
            d->freed_sentinel = 1;
            *dev = d;
            std::free(d);
        } else {
            *dev = nullptr;
        }
        return g_fault.fail_dev_init_rc;
    }
    if (g_fault.dev_init_return_null) {
        *dev = nullptr;
        return 0;
    }
    auto *d = new ac_drm_device{};
    d->tag = 0x474D;
    d->freed_sentinel = 0;
    *dev = d;
    ++g_fault.live_devs;
    return 0;
}

void ac_drm_device_deinitialize(struct ac_drm_device *dev) {
    if (!dev)
        return;
    ++g_fault.deinit_calls;
    /* ASan catches real use-after-free if dev was freed by ac_drm_device_initialize(). */
    if (dev->tag != 0x474D || dev->freed_sentinel != 0) {
        ++g_fault.bad_deinit_dangling;
        return;
    }
    dev->tag = 0;
    dev->freed_sentinel = 1;
    --g_fault.live_devs;
    delete dev;
}

bool ac_query_gpu_info(int, void *dev_p, struct radeon_info *info, bool, bool) {
    if (!dev_p || g_fault.fail_query_gpu_info)
        return false;
    std::memset(info, 0, sizeof(*info));
    info->gfx_level = g_fault.gfx_level;
    info->family = (g_fault.gfx_level == GFX12) ? CHIP_GFX1200 : CHIP_NAVI21;
    info->num_se = 2u;
    info->max_se = 2u;
    info->max_sa_per_se = 2u;
    info->max_good_cu_per_sa = 8u;
    info->max_good_cu_per_se = 16u;
    info->num_cu = 32u;
    info->max_render_backends = 8u;
    info->pfp_fw_version = 2680u;
    info->max_scratch_waves = 1024u;
    info->scratch_wavesize_granularity_shift = 8u;
    info->gfx12_supports_dcc_write_compress_disable =
        (g_fault.gfx_level == GFX12) && g_fault.supports_gfx12_dcc;
    std::snprintf(info->marketing_name, sizeof(info->marketing_name), "Mock RX 9060 XT");
    return true;
}

void ac_nir_set_options(const struct ac_compiler_info *, bool,
                        struct nir_shader_compiler_options *options) {
    if (options) options->dummy = 1;
}

void ac_get_scratch_tmpring_size(const struct radeon_info *info, uint32_t max_scratch_waves,
                                 uint32_t bytes_per_wave, uint32_t *out) {
    if (!out) return;
    *out = 0u;
    if (!info || info->max_se == 0u || max_scratch_waves == 0u || bytes_per_wave == 0u)
        return;
    const uint32_t waves_per_se = max_scratch_waves / info->max_se;
    const uint32_t wavesize_units = bytes_per_wave >> info->scratch_wavesize_granularity_shift;
    *out = (waves_per_se & 0xFFFu) | ((wavesize_units & 0x3FFFFu) << 12u);
}

void ac_build_attr_ring_descriptor(enum amd_gfx_level, bool, uint64_t va, uint32_t size,
                                   uint32_t, uint32_t desc[4]) {
    desc[0] = static_cast<uint32_t>(va & 0xFFFFFFFFull);
    desc[1] = static_cast<uint32_t>(va >> 32);
    desc[2] = size;
    desc[3] = 0u;
}

void ac_build_raw_buffer_descriptor(enum amd_gfx_level, bool, uint64_t va, uint64_t size,
                                    uint32_t desc[4]) {
    desc[0] = static_cast<uint32_t>(va & 0xFFFFFFFFull);
    desc[1] = static_cast<uint32_t>(va >> 32);
    desc[2] = static_cast<uint32_t>(size & 0xFFFFFFFFull);
    desc[3] = 0u;
}

int ac_drm_cs_ctx_create2(struct ac_drm_device *dev, uint32_t, uint32_t *ctx_id) {
    if (!dev || g_fault.fail_ctx_create_rc != 0)
        return g_fault.fail_ctx_create_rc ? g_fault.fail_ctx_create_rc : -22;
    *ctx_id = 7u;
    ++g_fault.live_ctxs;
    return 0;
}

int ac_drm_cs_ctx_free(struct ac_drm_device *dev, uint32_t ctx_id) {
    if (dev && ctx_id == 7u && g_fault.live_ctxs > 0)
        --g_fault.live_ctxs;
    return 0;
}

int ac_drm_bo_alloc(struct ac_drm_device *, struct amdgpu_bo_alloc_request *req,
                    struct ac_drm_bo *buf_handle) {
    const int idx = g_fault.bo_alloc_seq++;
    if (g_fault.fail_bo_alloc_at == idx)
        return -12;
    auto *fb = new FakeBo{};
    fb->size = req->alloc_size;
    fb->kms = g_next_kms++;
    g_kms_to_bo[fb->kms] = fb;
    g_fault.last_bo_alloc_flags = req->flags;
    g_fault.last_bo_alloc_align = req->phys_alignment;
    buf_handle->abo = fb;
    ++g_fault.live_bos;
    return 0;
}

int ac_drm_bo_free(struct ac_drm_device *, struct ac_drm_bo buf_handle) {
    auto *fb = static_cast<FakeBo *>(buf_handle.abo);
    if (!fb) return 0;
    if (fb->mapped)
        check_inflight_scratch_freed("ac_drm_bo_free", fb->mapped_va, fb->mapped_size);
    g_kms_to_bo.erase(fb->kms);
    --g_fault.live_bos;
    delete fb;
    return 0;
}

int ac_drm_bo_export(struct ac_drm_device *, struct ac_drm_bo buf_handle,
                     enum amdgpu_bo_handle_type, uint32_t *shared_handle) {
    auto *fb = static_cast<FakeBo *>(buf_handle.abo);
    *shared_handle = fb ? fb->kms : 0u;
    return fb ? 0 : -22;
}

bool ac_drm_darwin_has_vm_prt(struct ac_drm_device *) { return g_fault.supports_prt; }
struct acd_kext *ac_drm_darwin_kext(struct ac_drm_device *, uint32_t *) { return nullptr; }

int ac_drm_va_range_alloc(struct ac_drm_device *, enum amdgpu_gpu_va_range,
                          uint64_t size, uint64_t, uint64_t,
                          uint64_t *va_base_allocated, amdgpu_va_handle *va_range_handle, uint64_t) {
    if (g_fault.va_fault == VaFault::NoMemory) return -12;
    if (g_fault.va_fault == VaFault::NoHandle) return 0;
    auto *fv = new FakeVa{};
    fv->va = g_next_va;
    fv->size = size;
    g_next_va += (size + 0xFFFFull) & ~0xFFFFull;
    *va_base_allocated = fv->va;
    *va_range_handle = fv;
    ++g_fault.live_vas;
    switch (g_fault.va_fault) {
    case VaFault::Zero: *va_base_allocated = 0; break;
    case VaFault::Misaligned: ++*va_base_allocated; break;
    case VaFault::Noncanonical: *va_base_allocated = (1ull << 47) - 65536; break;
    case VaFault::Overflow: *va_base_allocated = ~65535ull; break;
    case VaFault::LateError: return -12;
    default: break;
    }
    return 0;
}

int ac_drm_va_range_free(amdgpu_va_handle va_range_handle) {
    auto *fv = static_cast<FakeVa *>(va_range_handle);
    if (!fv) return 0;
    check_inflight_scratch_freed("ac_drm_va_range_free", fv->va, fv->size);
    --g_fault.live_vas;
    delete fv;
    return 0;
}

int ac_drm_bo_va_op_raw(struct ac_drm_device *, uint32_t kms, uint64_t, uint64_t size,
                        uint64_t addr, uint64_t, uint32_t ops) {
    auto it = g_kms_to_bo.find(kms);
    FakeBo *fb = (it != g_kms_to_bo.end()) ? it->second : nullptr;
    if (ops == AMDGPU_VA_OP_MAP) {
        ++g_fault.live_maps;
        if (fb) {
            fb->mapped_va = addr;
            fb->mapped_size = size;
            fb->mapped = true;
        }
    } else if (ops == AMDGPU_VA_OP_UNMAP) {
        --g_fault.live_maps;
        check_inflight_scratch_freed("ac_drm_bo_va_op_raw(UNMAP)", addr, size);
        if (fb) {
            fb->mapped = false;
            fb->mapped_va = 0;
            fb->mapped_size = 0;
        }
    }
    return 0;
}

int ac_drm_bo_cpu_map(struct ac_drm_device *, struct ac_drm_bo bo, void **cpu) {
    auto *fb = static_cast<FakeBo *>(bo.abo);
    if (!fb) return -22;
    fb->cpu = std::calloc(1, static_cast<size_t>(fb->size));
    *cpu = fb->cpu;
    ++g_fault.live_cpu_maps;
    return 0;
}

bool ac_drm_darwin_has_userptr(struct ac_drm_device *) {
    return true;
}

int ac_drm_create_bo_from_user_mem(struct ac_drm_device *, void *cpu,
                                   uint64_t size, struct ac_drm_bo *bo) {
    if (!cpu || size == 0ull || !bo)
        return -22;
    if ((reinterpret_cast<uintptr_t>(cpu) & 4095ull) != 0ull || (size & 4095ull) != 0ull)
        return -22;
    FakeBo *fb = new FakeBo();
    fb->kms = g_next_kms++;
    fb->size = size;
    fb->cpu = cpu;
    fb->mapped = false;
    g_kms_to_bo[fb->kms] = fb;
    ++g_fault.live_bos;
    g_fault.last_userptr_cpu = cpu;
    g_fault.last_userptr_size = size;
    bo->abo = fb;
    return 0;
}

int ac_drm_bo_cpu_unmap(struct ac_drm_device *, struct ac_drm_bo bo) {
    auto *fb = static_cast<FakeBo *>(bo.abo);
    if (!fb || !fb->cpu) return 0;
    std::free(fb->cpu);
    fb->cpu = nullptr;
    --g_fault.live_cpu_maps;
    return 0;
}

int ac_drm_darwin_submit_pm4_timeline(struct ac_drm_device *, const struct acd_cs_plan *plan,
                                      const struct rdna4n_timeline_dep *, uint32_t,
                                      const struct rdna4n_timeline_dep *, uint32_t,
                                      uint64_t, struct rdna4n_cs_timeline_out *out) {
    if (!g_fault.submit_ok || !plan || !plan->ibs || plan->n_ibs == 0u || !out)
        return -38;

    InFlightSubmission sub;
    sub.seq = g_fault.next_submit_seq++;
    g_fault.last_submitted_seq = sub.seq;

    const struct rdna4n_cs_ib &ib = plan->ibs[0];
    const FakeBo *ib_bo = nullptr;
    for (const auto &kv : g_kms_to_bo) {
        const FakeBo *fb = kv.second;
        if (!fb->mapped || !fb->cpu || fb->mapped_size < ib.ib_bytes)
            continue;
        if (ib.va_start >= fb->mapped_va &&
            ib.va_start - fb->mapped_va <= fb->mapped_size - ib.ib_bytes) {
            ib_bo = fb;
            break;
        }
    }
    if (ib_bo) {
        const uint8_t *ib_cpu = static_cast<const uint8_t *>(ib_bo->cpu) +
                                (ib.va_start - ib_bo->mapped_va);
        const uint32_t *words = reinterpret_cast<const uint32_t *>(ib_cpu);
        const uint32_t nwords = ib.ib_bytes / static_cast<uint32_t>(sizeof(uint32_t));
        uint32_t lo = 0u, hi = 0u, tmpring = 0u;
        bool got_lo = false, got_hi = false, got_tmpring = false;
        uint32_t pos = 0u;
        while (pos < nwords) {
            const uint32_t hdr = words[pos];
            if (hdr == GM_NATIVE_PM4_PKT3_NOP1) {
                ++pos;
                continue;
            }
            if ((hdr >> 30u) != GM_NATIVE_PM4_TYPE3)
                break;
            const uint32_t op = (hdr >> 8u) & 0xFFu;
            const uint32_t cnt = ((hdr >> 16u) & 0x3FFFu) + 1u;
            if (pos + 1u + cnt > nwords)
                break;
            if (op == GM_NATIVE_PM4_OP_SET_SH_REG) {
                const uint32_t reg_off = words[pos + 1u];
                for (uint32_t j = 0u; j + 1u < cnt; ++j) {
                    const uint32_t byte_addr =
                        GM_NATIVE_GFX12_SH_REG_BASE + ((reg_off + j) << 2u);
                    const uint32_t val = words[pos + 2u + j];
                    if (byte_addr == GM_NATIVE_R_00B840_COMPUTE_DISPATCH_SCRATCH_BASE_LO) {
                        lo = val;
                        got_lo = true;
                    } else if (byte_addr == GM_NATIVE_R_00B844_COMPUTE_DISPATCH_SCRATCH_BASE_HI) {
                        hi = val;
                        got_hi = true;
                    } else if (byte_addr == GM_NATIVE_R_00B860_COMPUTE_TMPRING_SIZE) {
                        tmpring = val;
                        got_tmpring = true;
                    }
                }
            } else if (op == GM_NATIVE_PM4_OP_RELEASE_MEM && cnt == 7u) {
                const uint32_t dw1 = words[pos + 1u];
                const uint32_t dw2 = words[pos + 2u];
                const uint32_t va_lo = words[pos + 3u];
                const uint32_t va_hi = words[pos + 4u];
                const bool ok_hdr = (hdr & GM_NATIVE_PM4_SHADER_TYPE_COMPUTE) != 0u;
                const bool ok_dw1 =
                    (dw1 & 0x3Fu) == GM_NATIVE_PM4_EVENT_BOTTOM_OF_PIPE_TS &&
                    ((dw1 >> 8u) & 0xFu) == GM_NATIVE_PM4_EVENT_INDEX_TS_FENCE &&
                    (dw1 & GM_NATIVE_RM_GL2_WB) != 0u &&
                    (dw1 & GM_NATIVE_RM_SEQ_FORWARD) != 0u &&
                    (dw1 & GM_NATIVE_RM_CACHE_POLICY_BYPASS) == GM_NATIVE_RM_CACHE_POLICY_BYPASS;
                const bool ok_dw2 =
                    ((dw2 >> 29u) & 0x7u) == GM_NATIVE_RM_DATA_SEL_TIMESTAMP &&
                    ((dw2 >> 24u) & 0x3u) == GM_NATIVE_RM_INT_SEL_SEND_DATA_AFTER_WR_CONFIRM;
                if (ok_hdr && ok_dw1 && ok_dw2) {
                    const uint64_t va =
                        static_cast<uint64_t>(va_lo) | (static_cast<uint64_t>(va_hi) << 32u);
                    g_fault.parsed_timestamp_vas.push_back(va);
                } else {
                    g_fault.parsed_timestamp_all_valid = false;
                }
            }
            pos += 1u + cnt;
        }
        if (got_lo && got_hi && got_tmpring && tmpring != 0u) {
            sub.scratch_va = (static_cast<uint64_t>(lo) << 8u) |
                             (static_cast<uint64_t>(hi & 0xFFu) << 40u);
            ++g_fault.parsed_scratch_submits;
        }
    }

    g_inflight_submissions.push_back(sub);
    out->seqno = sub.seq;
    return 0;
}

int ac_drm_darwin_submit_pm4_gang_timeline(struct ac_drm_device *dev,
                                           const struct acd_cs_plan *plan,
                                           const struct rdna4n_timeline_dep *waits,
                                           uint32_t num_waits,
                                           const struct rdna4n_timeline_dep *signals,
                                           uint32_t num_signals,
                                           uint64_t timeout_ns,
                                           struct rdna4n_cs_timeline_out *out,
                                           uint64_t *out_comp_seqno) {
    if (!plan || !plan->ibs || plan->n_ibs < 2u || !out || !out_comp_seqno)
        return -22;
    if (num_waits != 0u || num_signals != 0u)
        return -95; /* -ENOTSUP */
    int r = ac_drm_darwin_submit_pm4_timeline(dev, plan, waits, num_waits,
                                              signals, num_signals, timeout_ns, out);
    if (r != 0)
        return r;
    const uint64_t cseq = g_fault.next_submit_seq++;
    InFlightSubmission comp_sub;
    comp_sub.seq = cseq;
    g_inflight_submissions.push_back(comp_sub);
    *out_comp_seqno = cseq;
    return 0;
}

int ac_drm_darwin_wait_seqno(struct ac_drm_device *, uint64_t seqno, uint64_t, bool *busy) {
    if (!g_fault.submit_ok) {
        if (busy) *busy = true;
        return -38;
    }
    if (seqno == 0ull || g_fault.gpu_completed_seq >= seqno) {
        if (busy) *busy = false;
        if (seqno > g_fault.gpu_completed_seq)
            g_fault.gpu_completed_seq = seqno;
        return 0;
    }
    if (busy) *busy = true;
    return 0;
}

uint64_t ac_drm_darwin_peek_retired_seqno(struct ac_drm_device *dev, uint32_t hw_ip_type) {
    if (!dev || dev->tag != 0x474D || dev->freed_sentinel != 0)
        return 0ull;
    if (hw_ip_type == AMDGPU_HW_IP_COMPUTE)
        return g_fault.peek_compute_seq;
    if (hw_ip_type == AMDGPU_HW_IP_GFX)
        return g_fault.peek_gfx_seq;
    /* SDMA multi-slot out-of-order invariant: always returns 0. */
    return 0ull;
}

uint32_t ac_get_compute_resource_limits(const struct radeon_info *, uint32_t, uint32_t) {
    return 0u;
}

int ac_drm_cs_submit_raw2(struct ac_drm_device *, uint32_t, uint32_t, int,
                          struct drm_amdgpu_cs_chunk *, uint64_t *) {
    return -38;
}

int ac_drm_cs_query_fence_status(struct ac_drm_device *, uint32_t, uint32_t, uint32_t,
                                 uint32_t, uint64_t, uint64_t, uint64_t, uint32_t *) {
    return -38;
}

void nir_lower_vars_to_scratch(struct nir_shader *, int, int (*)(void *), int (*)(void *)) {}
void ac_nir_lower_indirect_derefs(struct nir_shader *) {}
void nir_lower_vars_to_ssa(struct nir_shader *) {}
void nir_lower_idiv(struct nir_shader *, const struct nir_lower_idiv_options *) {}
void nir_opt_dce(struct nir_shader *) {}
int glsl_get_natural_size_align_bytes(void *) { return 4; }

} // extern "C"

void gm_mesa_cleanup_air_nir(nir_shader *) {}
gm_aco_compiled_shader gm_mesa_compile_compute_nir_gfx12(
    nir_shader *, const struct radeon_info *, const gm_aco_compute_compile_options &) {
    gm_aco_compiled_shader s;
    s.error = "stub";
    return s;
}
nir_shader *gm_mesa_deserialize_nir(const uint8_t *, size_t,
                                    const nir_shader_compiler_options *, std::string &e) {
    e = "stub";
    return nullptr;
}
gm_aco_compiled_shader gm_meta_compile_buffer_copy(enum radeon_family,
                                                   const gm_meta_compile_options &) {
    gm_aco_compiled_shader s;
    s.error = "stub";
    return s;
}
nir_shader *gm_nir_build_meta_buffer_copy(const nir_shader_compiler_options *) {
    return nullptr;
}
gm_aco_compiled_shader gm_meta_compile_icb_expand_compute(enum radeon_family,
                                                          const gm_meta_compile_options &) {
    gm_aco_compiled_shader s;
    s.error = "stub";
    return s;
}

namespace gm::air {
bool unwrap_bitcode(const uint8_t *, size_t, const uint8_t *&, size_t &, std::string &e) {
    e = "stub"; return false;
}
bool parse_air_bitcode(const uint8_t *, size_t, AirModule &, std::string &e) {
    e = "stub"; return false;
}
bool parse_air_metadata(AirModule &, std::string &e) {
    e = "stub"; return false;
}
std::string extract_itanium_base_name(const std::string &s) { return s; }
GmAirNirOutput lower_air_to_nir(const GmAirCompilerOptions &, const AirModule &,
                                const AirEntryPointMeta &, const GmAirLoweringOptions &) {
    return {};
}
bool parse_mtlb(const uint8_t *, size_t, bool, MtlbArchive &, std::string &e) {
    e = "stub"; return false;
}
} // namespace gm::air

namespace gm::native {

BarClassification classify_bar_from_radeon_info(const struct radeon_info *) {
    BarClassification b{};
    b.bar_class = BarClass::FullBar;
    return b;
}

PlacementDecision choose_memory_placement(BarClass, StorageMode, CpuCacheMode, bool) {
    PlacementDecision p{};
    p.valid = true;
    p.domain = MemDomain::Gtt;
    p.vm_flags = kVmFlagReadable | kVmFlagWriteable | kVmFlagMtypeUc;
    p.cpu_mapped = true;
    return p;
}

NativeMemBackendOps make_darwin_mem_backend(void *) {
    NativeMemBackendOps ops{};
    ops.alloc_bo = fake_mem_alloc;
    ops.free_bo = fake_mem_free;
    return ops;
}

PureVramRecyclePool::PureVramRecyclePool(NativeMemBackendOps ops,
                                         uint64_t vram_cap_bytes,
                                         uint64_t gtt_cap_bytes)
    : ops_(ops), vram_cap_bytes_(vram_cap_bytes), gtt_cap_bytes_(gtt_cap_bytes) {}

PureVramRecyclePool::~PureVramRecyclePool() {
    flush_all();
}

bool PureVramRecyclePool::acquire(uint64_t size, uint64_t align, MemDomain dom,
                                  uint64_t vm_flags, bool cpu_map, uint64_t,
                                  bool, NativeBo &out_bo, bool *out_reused,
                                  std::string &out_error) {
    if (out_reused) *out_reused = false;
    return ops_.alloc_bo(ops_.ctx, size, align, dom, vm_flags, cpu_map, &out_bo, &out_error);
}

void PureVramRecyclePool::recycle(NativeBo &bo) {
    if (bo.bo_opaque)
        ops_.free_bo(ops_.ctx, &bo);
    bo = {};
}

void PureVramRecyclePool::flush_all() {}

NativeCodeHeap::~NativeCodeHeap() { shutdown(); }

bool NativeCodeHeap::init(NativeMemBackendOps ops, uint64_t size, std::string &out_error) {
    ops_ = ops;
    return ops_.alloc_bo(ops_.ctx, size, 4096ull, MemDomain::Vram,
                         kVmFlagReadable | kVmFlagExecutable, true, &bo_, &out_error);
}

void NativeCodeHeap::shutdown() {
    if (bo_.bo_opaque && ops_.free_bo)
        ops_.free_bo(ops_.ctx, &bo_);
    bo_ = {};
}

bool NativeCodeHeap::upload_isa(const uint32_t *, size_t, uint64_t &, std::string &e) {
    e = "stub"; return false;
}

struct NativeSurfaceContext::Impl {
    bool initialized = false;
};

NativeSurfaceContext::NativeSurfaceContext() : impl_(new Impl()) {}
NativeSurfaceContext::~NativeSurfaceContext() {
    shutdown();
}
bool NativeSurfaceContext::init_from_radeon_info(const struct radeon_info *, std::string &) {
    if (impl_) impl_->initialized = true;
    return true;
}
void NativeSurfaceContext::shutdown() {
    if (impl_) impl_->initialized = false;
}
bool NativeSurfaceContext::compute_layout(const NativeTextureDesc &, NativeSurfaceLayout &,
                                          std::string &e) const {
    e = "stub"; return false;
}
const PixelFormatInfo *lookup_pixel_format(PixelFormat) { return nullptr; }

bool submit_with_timelines(const NativeTimelineBackendOps &, uint32_t, const NativeSubmitIb *,
                           uint32_t, const std::vector<NativeTimelineSubmitWait> &,
                           const std::vector<NativeTimelineSubmitSignal> &, uint64_t,
                           NativeTimelineSubmitOut &, uint32_t *, std::string &e) {
    e = "stub"; return false;
}

NativeTimelineBackendOps make_darwin_timeline_backend(void *) { return {}; }
NativeTimelineRoPage::~NativeTimelineRoPage() = default;
bool NativeTimelineRoPage::attach(const NativeTimelineBackendOps &) { return false; }
void NativeTimelineRoPage::detach() {}

} // namespace gm::native

int main() {
    using gm::native::NativeComputeRunner;
    using gm::native::NativeCompiledKernel;
    using gm::native::NativeDispatchSpec;
    using gm::native::NativeGfxRunner;
    using gm::native::NativeSubmitOptions;
    using gm::native::NativeSubmitResult;
    std::string err;

    /* --- NativeComputeRunner tests --- */
    {
        g_fault.reset_scenario();
        NativeComputeRunner runner;
        check(!runner.reserve_sparse_va(65536, err), "PRT rejects uninitialized runner");
        check(runner.init(err), "PRT runner initialized");
        int initial = g_fault.live_vas;
        check(!runner.reserve_sparse_va(65536, err), "PRT requires kernel capability");
        g_fault.supports_prt = true;
        for (auto size : {0ull, 16384ull, 65535ull, 65537ull, 1ull << 47})
            check(!runner.reserve_sparse_va(size, err), "PRT rejects invalid layout");
        for (auto fault : {VaFault::NoMemory, VaFault::NoHandle, VaFault::Zero, VaFault::Misaligned,
                           VaFault::Noncanonical, VaFault::Overflow, VaFault::LateError}) {
            g_fault.va_fault = fault;
            auto failed = runner.reserve_sparse_va(131072, err);
            check(!failed && g_fault.live_vas == initial, "PRT allocation failure rolls back");
        }
        g_fault.va_fault = VaFault::None;
        auto va = runner.reserve_sparse_va(65536, err);
        check(va && va->size == 65536 && va->gpu_va && !(va->gpu_va % 65536) &&
              g_fault.live_vas == initial + 1, "PRT aligned reservation");
        auto retained = va;
        va.reset();
        runner.shutdown();
        check(g_fault.live_devs == 1 && g_fault.live_vas == 1 && !g_fault.live_bos &&
              !g_fault.live_maps, "PRT reservation retains only the device and VA");
        retained.reset();
        check(g_fault.all_balanced(), "PRT last reference releases VA and device");
    }
    {
        g_fault.reset_scenario();
        g_fault.fail_dev_init_rc = -5;
        g_fault.dev_init_leave_dangling = true;
        {
            NativeComputeRunner r;
            check(!r.init(err), "Compute: init fails on dangling ac_drm_device_initialize");
            r.shutdown();
            r.shutdown();
        }
        check(g_fault.all_balanced(), "Compute: zero UAF/leak on dangling dev_init failure");
    }
    {
        g_fault.reset_scenario();
        g_fault.dev_init_return_null = true;
        {
            NativeComputeRunner r;
            check(!r.init(err), "Compute: init fails on null dev with rc=0");
            r.shutdown();
        }
        check(g_fault.all_balanced(), "Compute: balanced on null dev");
    }
    {
        g_fault.reset_scenario();
        g_fault.fail_query_gpu_info = true;
        {
            NativeComputeRunner r;
            check(!r.init(err), "Compute: init fails when ac_query_gpu_info fails (hung GPU)");
            r.shutdown();
            r.shutdown();
        }
        check(g_fault.all_balanced(), "Compute: balanced after ac_query_gpu_info failure + double shutdown");
    }
    {
        g_fault.reset_scenario();
        g_fault.gfx_level = GFX10;
        {
            NativeComputeRunner r;
            check(!r.init(err), "Compute: init fails on non-GFX12 GPU");
            r.shutdown();
        }
        check(g_fault.all_balanced(), "Compute: balanced after non-GFX12 failure");
    }
    {
        g_fault.reset_scenario();
        g_fault.fail_ctx_create_rc = -19;
        {
            NativeComputeRunner r;
            check(!r.init(err), "Compute: init fails on ac_drm_cs_ctx_create2 failure");
            r.shutdown();
        }
        check(g_fault.all_balanced(), "Compute: balanced after ctx_create failure");
    }
    for (int i = 0; i < 4; ++i) {
        g_fault.reset_scenario();
        g_fault.fail_bo_alloc_at = i;
        {
            NativeComputeRunner r;
            char label[96];
            std::snprintf(label, sizeof(label), "Compute: partial-init BO[%d] alloc failure teardown", i);
            check(!r.init(err), label);
            r.shutdown();
            r.shutdown();
        }
        char bal[96];
        std::snprintf(bal, sizeof(bal), "Compute: zero leak after BO[%d] failure", i);
        check(g_fault.all_balanced(), bal);
    }
    {
        g_fault.reset_scenario();
        {
            NativeComputeRunner r;
            check(r.init(err) && r.is_initialized(), "Compute: full init succeeds");
            r.shutdown();
            check(!r.is_initialized() && r.radeon_info() == nullptr, "Compute: state cleared on shutdown");
            r.shutdown();
            r.shutdown();
        }
        check(g_fault.all_balanced(), "Compute: balanced after full init + triple shutdown");
    }
    {
        g_fault.reset_scenario();
        g_inflight_submissions.clear();
        g_kms_to_bo.clear();
        g_fault.submit_ok = true;

        NativeComputeRunner r;
        check(r.init(err), "Scratch: runner init succeeds");

        NativeCompiledKernel small_kernel{};
        small_kernel.code_va = 0x10000000ull;
        small_kernel.code_size = 256u;
        small_kernel.wave_size = 64u;
        small_kernel.num_user_sgprs = 4u;
        small_kernel.rsrc1 = 0x200C0003u;
        small_kernel.rsrc2 = 0x00001B89u;
        small_kernel.rsrc3 = 0x00000050u;
        small_kernel.scratch_bytes_per_wave = 1024u;

        NativeCompiledKernel large_kernel = small_kernel;
        large_kernel.scratch_bytes_per_wave = 4096u;

        NativeDispatchSpec small_spec{};
        small_spec.kernel = &small_kernel;
        small_spec.threads[0] = 64u;
        small_spec.threads[1] = 1u;
        small_spec.threads[2] = 1u;
        small_spec.groups[0] = 4u;
        small_spec.groups[1] = 1u;
        small_spec.groups[2] = 1u;

        NativeDispatchSpec large_spec = small_spec;
        large_spec.kernel = &large_kernel;

        NativeSubmitOptions opts;
        opts.force_sync_wait = false;
        opts.hazard_track_override = 0;
        opts.timeout_ns = 1000000ull;

        uint64_t seq1 = 0ull;
        NativeSubmitResult first = r.run_dispatches_async({small_spec}, opts, seq1);
        check(first.ok && seq1 != 0ull && first.scratch_va != 0ull,
              "Scratch: first async dispatch allocates scratch");
        check(g_fault.parsed_scratch_submits == 1,
              "Scratch: submitted IB programs scratch base");
        check(r.in_flight_slots() == 1u, "Scratch: first dispatch remains in flight");
        const int live_bos_before_growth = g_fault.live_bos;

        uint64_t seq2 = 0ull;
        NativeSubmitResult blocked = r.run_dispatches_async({large_spec}, opts, seq2);
        check(!blocked.ok, "Scratch: growth fails closed while prior dispatch is in flight");
        check(g_fault.uaf_violations == 0,
              "Scratch: failed growth does not free in-flight scratch BO");
        check(g_fault.live_bos == live_bos_before_growth,
              "Scratch: failed growth leaves scratch BOs unchanged");
        check(r.in_flight_slots() == 1u, "Scratch: failed growth keeps prior slot in flight");

        NativeSubmitResult external =
            r.run_external_compute_ib(0x20000000ull, 8u, 4096u, 1000000ull);
        check(!external.ok,
              "Scratch: external IB growth fails closed while queue is busy");
        check(g_fault.uaf_violations == 0 && g_fault.live_bos == live_bos_before_growth,
              "Scratch: external growth leaves in-flight scratch intact");

        g_fault.gpu_completed_seq = seq1;
        NativeSubmitResult grown = r.run_dispatches_async({large_spec}, opts, seq2);
        check(grown.ok && seq2 != 0ull, "Scratch: growth succeeds after queue drains");
        check(grown.scratch_va != first.scratch_va,
              "Scratch: larger scratch BO replaces old VA");
        check(g_fault.uaf_violations == 0,
              "Scratch: old scratch BO survives drain and swap");
        check(g_fault.live_bos == live_bos_before_growth + 1,
              "Scratch: old scratch BO is retained for deferred release");
        check(g_fault.parsed_scratch_submits == 2,
              "Scratch: grown dispatch programs the new scratch base");

        uint64_t seq3 = 0ull;
        NativeSubmitResult reclaimed = r.run_dispatches_async({large_spec}, opts, seq3);
        check(reclaimed.ok && seq3 != 0ull,
              "Scratch: same-size dispatch after drain succeeds");
        check(reclaimed.scratch_va == grown.scratch_va,
              "Scratch: same-size dispatch reuses current scratch BO");
        check(g_fault.live_bos == live_bos_before_growth,
              "Scratch: retired scratch BO is freed on next reclaim");
        check(g_fault.uaf_violations == 0,
              "Scratch: reclaim does not free in-flight scratch BO");

        g_fault.gpu_completed_seq = g_fault.last_submitted_seq;
        r.shutdown();
        check(g_fault.all_balanced(), "Scratch: shutdown drains and frees all scratch BOs");
    }

    /* --- NativeGfxRunner tests --- */
    {
        g_fault.reset_scenario();
        g_fault.fail_dev_init_rc = -5;
        g_fault.dev_init_leave_dangling = true;
        {
            NativeGfxRunner g;
            check(!g.init(err), "Gfx: init fails on dangling ac_drm_device_initialize");
            g.shutdown();
            g.shutdown();
        }
        check(g_fault.all_balanced(), "Gfx: zero UAF/leak on dangling dev_init failure");
    }
    {
        g_fault.reset_scenario();
        g_fault.fail_query_gpu_info = true;
        {
            NativeGfxRunner g;
            check(!g.init(err), "Gfx: init fails when ac_query_gpu_info fails (hung GPU)");
            g.shutdown();
            g.shutdown();
        }
        check(g_fault.all_balanced(), "Gfx: balanced after ac_query_gpu_info failure + double shutdown");
    }
    for (int i = 0; i < 6; ++i) {
        g_fault.reset_scenario();
        g_fault.fail_bo_alloc_at = i;
        {
            NativeGfxRunner g;
            char label[96];
            std::snprintf(label, sizeof(label), "Gfx: partial-init BO[%d] alloc failure teardown", i);
            check(!g.init(err), label);
            g.shutdown();
            g.shutdown();
        }
        char bal[96];
        std::snprintf(bal, sizeof(bal), "Gfx: zero leak after BO[%d] failure", i);
        check(g_fault.all_balanced(), bal);
    }
    {
        g_fault.reset_scenario();
        {
            NativeGfxRunner g;
            check(g.init(err) && g.is_initialized(), "Gfx: full init succeeds");
            g.shutdown();
            check(!g.is_initialized() && g.marketing_name().empty(), "Gfx: state cleared on shutdown");
            g.shutdown();
            g.shutdown();
        }
        check(g_fault.all_balanced(), "Gfx: balanced after full init + triple shutdown");
    }

    /* Timestamp runner seam: fail-closed caps/sample + valid RELEASE_MEM(TIMESTAMP) IB emit. */
    {
        g_fault.reset_scenario();
        g_fault.submit_ok = true;
        NativeComputeRunner r;
        uint32_t vbits = 99u;
        double pns = 99.0;
        uint64_t ticks = 999ull;
        check(!r.query_timestamp_caps(vbits, pns) && vbits == 0u && pns == 0.0,
              "Timestamp: uninitialized query_timestamp_caps fails closed");
        check(!r.sample_gpu_timestamp(ticks, err) && ticks == 0ull,
              "Timestamp: uninitialized sample_gpu_timestamp fails closed");
        check(r.init(err) && r.is_initialized(), "Timestamp: runner init succeeds");
        check(!r.query_timestamp_caps(vbits, pns) && vbits == 0u && pns == 0.0,
              "Timestamp: missing kext cap fails closed");
        check(!r.sample_gpu_timestamp(ticks, err) && ticks == 0ull,
              "Timestamp: missing kext cap sample fails closed to 0");

        uint64_t seq = 0ull;
        const uint64_t bad_align = 0x0000000100001004ull;
        const uint64_t good_va = 0x0000000100001000ull;
        check(!r.submit_timestamp_write_async(0ull, false, 1000000ull, seq).ok && seq == 0ull,
              "Timestamp: null VA rejected");
        check(!r.submit_timestamp_write_async(bad_align, false, 1000000ull, seq).ok && seq == 0ull,
              "Timestamp: unaligned VA rejected");
        check(!r.submit_timestamp_write_async(0x00FF000100001000ull, false, 1000000ull, seq).ok,
              "Timestamp: non-canonical VA rejected");

        const auto ts_res = r.submit_timestamp_write_async(good_va, false, 1000000ull, seq);
        check(ts_res.ok && seq != 0ull, "Timestamp: standalone submit succeeds");
        check(g_fault.parsed_timestamp_all_valid &&
                  g_fault.parsed_timestamp_vas.size() == 1u &&
                  g_fault.parsed_timestamp_vas[0] == good_va,
              "Timestamp: standalone IB emits valid RELEASE_MEM(TIMESTAMP, DATA_SEL=3, INT_SEL=3)");

        /* Fused start + end timestamps bracketing a compute dispatch in one IB. */
        g_fault.parsed_timestamp_vas.clear();
        g_fault.parsed_timestamp_all_valid = true;
        NativeCompiledKernel k;
        k.name = "ts_probe";
        k.code_va = 0x0000000100200000ull;
        k.code_size = 64u;
        k.wave_size = 32u;
        k.num_vgprs = 8u;
        k.num_sgprs = 8u;
        k.rsrc1 = 0x00000041u;
        k.rsrc2 = 0x00000000u;
        k.num_user_sgprs = 4u;
        NativeDispatchSpec ds;
        ds.kernel = &k;
        ds.threads[0] = 64u;
        ds.groups[0] = 1u;
        NativeSubmitOptions opts;
        opts.force_async_submit = true;
        opts.timestamp_writes = {
            {0u, good_va, false},
            {1u, good_va + 8ull, true},
        };
        uint64_t dseq = 0ull;
        const auto d_res = r.run_dispatches_async({ds}, opts, dseq);
        check(d_res.ok && dseq != 0ull, "Timestamp: fused dispatch submit succeeds");
        check(g_fault.parsed_timestamp_all_valid &&
                  g_fault.parsed_timestamp_vas.size() == 2u &&
                  g_fault.parsed_timestamp_vas[0] == good_va &&
                  g_fault.parsed_timestamp_vas[1] == good_va + 8ull,
              "Timestamp: fused compute IB emits both start and end RELEASE_MEM(TIMESTAMP)");
        g_fault.gpu_completed_seq = dseq;
        r.shutdown();
        check(g_fault.all_balanced(), "Timestamp: balanced after shutdown");
    }

    /* Ordered vs unordered compute dispatch initiator packets. */
    {
        uint32_t words[256] = {};
        gm_native_compute_ib_t ib = {};
        gm_native_ib_init(&ib, words, 256u);
        gm_native_compute_encoder_t enc = {};
        gm_native_encoder_init(&enc, &ib, nullptr);
        gm_native_compute_dispatch_t d = {};
        d.code_va = 0x0000000100200000ull;
        d.rsrc1 = 0x00000041u;
        d.wave_size = 64u;
        d.threads[0] = 64u; d.threads[1] = 1u; d.threads[2] = 1u;
        d.groups[0] = 8u; d.groups[1] = 1u; d.groups[2] = 1u;
        d.num_user_sgprs = 4u;
        d.ordered = false;
        check(gm_native_encoder_emit_dispatch(&enc, &d, nullptr),
              "Ordered: unordered direct dispatch emitted");
        const uint32_t unord_init = words[ib.len_dw - 1u];
        check(unord_init == GM_NATIVE_DISP_INITIATOR_W64 &&
                  (unord_init & GM_NATIVE_DISP_ORDER_MODE) != 0u,
              "Ordered: default unordered W64 preserves ORDER_MODE");
        d.ordered = true;
        check(gm_native_encoder_emit_dispatch(&enc, &d, nullptr),
              "Ordered: ordered direct dispatch emitted");
        const uint32_t ord_init = words[ib.len_dw - 1u];
        check(ord_init == (GM_NATIVE_DISP_INITIATOR_W64 & ~GM_NATIVE_DISP_ORDER_MODE) &&
                  (ord_init & GM_NATIVE_DISP_ORDER_MODE) == 0u,
              "Ordered: ordered W64 clears ORDER_MODE");
        check(gm_native_encoder_emit_dispatch_indirect(&enc, &d, 0x0000000100300000ull, 0ull, 0ull, nullptr),
              "Ordered: ordered indirect dispatch emitted");
        const uint32_t ord_ind_init = words[ib.len_dw - 1u];
        check((ord_ind_init & GM_NATIVE_DISP_ORDER_MODE) == 0u,
              "Ordered: ordered indirect dispatch clears ORDER_MODE");
    }

    /* UMQ completed_seq, SDMA no-peek invariant, Private DCC flags, and sub-page host_import. */
    {
        using gm::native::NativeBuffer;
        using gm::native::NativeGfxRunner;
        g_fault.reset_scenario();
        g_fault.supports_gfx12_dcc = true;
        NativeComputeRunner r;
        check(r.init(err) && r.device_has_gfx12_dcc(), "RunnerFixes: init + gfx12 dcc cap");

        constexpr uint64_t kUmqCompTag = (1ull << 59) | (1ull << 60);
        g_fault.peek_compute_seq = kUmqCompTag | 0x2Aull;
        g_fault.peek_sdma_sentinel = 0x9999ull;
        check(r.completed_seq() == (kUmqCompTag | 0x2Aull),
              "RunnerFixes: Compute completed_seq returns UMQ-tagged peek seqno");
        check(r.completed_sdma_seq() == 0ull,
              "RunnerFixes: completed_sdma_seq never advances from scalar peek");

        NativeBuffer dcc_bo{};
        check(r.alloc_private_buffer_aligned(16384ull, 65536ull, dcc_bo, err, true),
              "RunnerFixes: private DCC alloc succeeds");
        check(dcc_bo.has_gfx12_dcc &&
                  (g_fault.last_bo_alloc_flags & AMDGPU_GEM_CREATE_GFX12_DCC) != 0ull &&
                  (g_fault.last_bo_alloc_flags & AMDGPU_GEM_CREATE_NO_CPU_ACCESS) != 0ull &&
                  g_fault.last_bo_alloc_align >= 262144ull &&
                  dcc_bo.size >= 262144ull,
              "RunnerFixes: private DCC BO sets GFX12_DCC|NO_CPU_ACCESS and >=256KiB alignment");
        r.free_buffer(dcc_bo);

        NativeBuffer nodcc_bo{};
        check(r.alloc_private_buffer_aligned(16384ull, 65536ull, nodcc_bo, err, false),
              "RunnerFixes: private non-DCC alloc succeeds");
        check(!nodcc_bo.has_gfx12_dcc &&
                  (g_fault.last_bo_alloc_flags & AMDGPU_GEM_CREATE_GFX12_DCC) == 0ull,
              "RunnerFixes: non-DCC alloc clears AMDGPU_GEM_CREATE_GFX12_DCC");
        r.free_buffer(nodcc_bo);

        NativeBuffer huge_bo{};
        check(r.alloc_private_buffer_aligned((128ull << 20) + 4096ull, 65536ull, huge_bo, err, true),
              "RunnerFixes: >128MiB private texture downgrades cleanly");
        check(!huge_bo.has_gfx12_dcc &&
                  (g_fault.last_bo_alloc_flags & AMDGPU_GEM_CREATE_GFX12_DCC) == 0ull,
              "RunnerFixes: >128MiB texture clears GFX12_DCC to match PTE.DCC=0");
        r.free_buffer(huge_bo);

        alignas(4096) uint8_t backing_pages[8192] = {};
        void *sub_ptr = backing_pages + 3072u;
        NativeBuffer imp{};
        check(r.import_host_buffer(sub_ptr, 2048u, true, imp, err),
              "RunnerFixes: cross-page sub-page host_import succeeds");
        check(g_fault.last_userptr_cpu == backing_pages &&
                  g_fault.last_userptr_size == 8192ull &&
                  imp.gpu_va == imp.mapped_va + 3072ull &&
                  imp.mapped_size == 8192ull &&
                  imp.is_read_only,
              "RunnerFixes: sub-page host_import aligns BO to pages and adds page_offset to gpu_va");
        r.free_buffer(imp);

        r.shutdown();

        NativeGfxRunner g;
        check(g.init(err), "RunnerFixes: GFX runner init succeeds");
        g_fault.peek_gfx_seq = (1ull << 59) | 0x44ull;
        check(g.completed_seq() == ((1ull << 59) | 0x44ull),
              "RunnerFixes: GFX completed_seq returns UMQ-tagged peek seqno");
        g.shutdown();
        check(g_fault.all_balanced(), "RunnerFixes: balanced BO/VA/map/dev after shutdown");
    }

    /* End-to-end Compute range hazard + 16-entry stage table LRU inside run_dispatches_async. */
    {
        g_fault.reset_scenario();
        g_fault.submit_ok = true;
        NativeComputeRunner r;
        check(r.init(err) && r.is_initialized(), "ComputeOpt: runner init succeeds");

        NativeCompiledKernel k_a, k_b;
        k_a.name = "opt_a";
        k_a.code_va = 0x0000000100200000ull;
        k_a.code_size = 64u;
        k_a.wave_size = 64u;
        k_a.num_vgprs = 8u;
        k_a.num_sgprs = 8u;
        k_a.rsrc1 = 0x00000041u;
        k_a.num_user_sgprs = 4u;
        k_b = k_a;
        k_b.name = "opt_b";
        k_b.code_va = 0x0000000100210000ull;

        const uint64_t heap_va = 0x0000000200000000ull;
        NativeDispatchSpec d0;
        d0.kernel = &k_a;
        d0.threads[0] = 64u; d0.groups[0] = 1u;
        d0.buffer_vas = {heap_va};
        d0.buffer_access_flags = {GM_NATIVE_HAZARD_ACCESS_WRITE | GM_NATIVE_HAZARD_ACCESS_READ};
        d0.buffer_ranges = {{77u, 0ull, 4096ull, GM_NATIVE_HAZARD_ACCESS_WRITE | GM_NATIVE_HAZARD_ACCESS_READ}};

        NativeDispatchSpec d1;
        d1.kernel = &k_b;
        d1.threads[0] = 64u; d1.groups[0] = 1u;
        d1.buffer_vas = {heap_va + 4096ull};
        d1.buffer_access_flags = {GM_NATIVE_HAZARD_ACCESS_READ};
        d1.buffer_ranges = {{77u, 4096ull, 4096ull, GM_NATIVE_HAZARD_ACCESS_READ}};

        /* Disjoint range on same MTLHeap BO 77 -> zero L0 barrier + barrier elided. */
        NativeSubmitOptions opts;
        opts.force_async_submit = true;
        opts.hazard_track_override = 1;
        uint64_t seq0 = 0ull;
        const auto r_disjoint = r.run_dispatches_async({d0, d1}, opts, seq0);
        check(r_disjoint.ok && seq0 != 0ull, "ComputeOpt: disjoint range dispatch submit ok");
        check(r_disjoint.l0_barriers == 0u && r_disjoint.barriers_elided == 1u,
              "ComputeOpt: disjoint MTLHeap subranges emit l0_barriers==0 & barriers_elided==1");
        g_fault.gpu_completed_seq = seq0;

        /* Alternating A-B-A-B stage tables in 1 IB hit 16-entry LRU twice. */
        NativeDispatchSpec a0 = d0;
        a0.buffer_access_flags = {GM_NATIVE_HAZARD_ACCESS_READ};
        a0.buffer_ranges = {{80u, 0ull, 4096ull, GM_NATIVE_HAZARD_ACCESS_READ}};
        a0.buffer_vas = {0x0000000201000000ull};
        NativeDispatchSpec b0 = d1;
        b0.buffer_access_flags = {GM_NATIVE_HAZARD_ACCESS_READ};
        b0.buffer_ranges = {{81u, 0ull, 4096ull, GM_NATIVE_HAZARD_ACCESS_READ}};
        b0.buffer_vas = {0x0000000202000000ull};

        uint64_t seq1 = 0ull;
        const auto r_lru = r.run_dispatches_async({a0, b0, a0, b0}, opts, seq1);
        check(r_lru.ok && seq1 != 0ull, "ComputeOpt: A-B-A-B alternating submit ok");
        check(r_lru.stage_table_reuses == 2u,
              "ComputeOpt: A-B-A-B dispatches hit 16-entry stage table LRU twice");
        g_fault.gpu_completed_seq = seq1;

        r.shutdown();
        check(g_fault.all_balanced(), "ComputeOpt: balanced after shutdown");
    }

    std::printf("\n=== Native Runner Shutdown Summary: %d PASS, %d FAIL ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
