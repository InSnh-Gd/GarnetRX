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

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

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
    bool supports_sdma_timeline = false;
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
    int gang_submit_calls = 0;
    int gang_fail_gfx_rc = 0;
    std::string service_class_before_dev_init;
    std::string last_service_class;
    std::vector<rdna4n_timeline_dep> last_gang_waits;
    std::vector<rdna4n_timeline_dep> last_gang_signals;
    uint64_t last_ace_scratch_va = 0ull;
    uint32_t last_ace_tmpring = 0u;
    uint64_t last_gfx_scratch_va = 0ull;
    uint32_t last_gfx_tmpring = 0u;
    bool last_gfx_saw_spi_tmpring = false;
    bool fail_wait_seqno = false;
    bool fake_tl_submit_enabled = false;
    bool fake_tl_return_deferred = false;
    uint64_t fake_tl_return_seq = 0x7777ull;
    size_t fake_tl_last_wait_count = 0u;
    size_t fake_tl_last_signal_count = 0u;
    uint32_t fake_tl_last_ring_mask = 0u;
    uint32_t fake_tl_last_ip_type = 0u;
    int fake_sdma_tl_rc = 0;
    int fake_tl_submit_calls = 0;
    bool fake_sdma_submit_ok = false;
    bool fail_va_replace = false;
    uint64_t last_replace_va = 0ull;
    uint32_t last_replace_kms = 0u;
    int fake_sdma_submit_rc = -38;
    bool fake_meta_compile_ok = false;
    int sdma_const_fill_submits = 0;
    uint64_t last_map_vm_flags = 0ull;

    void reset_scenario() {
        supports_prt = false;
        supports_sdma_timeline = false;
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
        gang_submit_calls = 0;
        gang_fail_gfx_rc = 0;
        last_gang_waits.clear();
        last_gang_signals.clear();
        last_ace_scratch_va = 0ull;
        last_ace_tmpring = 0u;
        last_gfx_scratch_va = 0ull;
        last_gfx_tmpring = 0u;
        last_gfx_saw_spi_tmpring = false;
        fail_wait_seqno = false;
        fake_tl_submit_enabled = false;
        fake_tl_return_deferred = false;
        fake_tl_return_seq = 0x7777ull;
        fake_tl_last_wait_count = 0u;
        fake_tl_last_signal_count = 0u;
        fake_tl_last_ring_mask = 0u;
        fake_tl_last_ip_type = 0u;
        fake_sdma_tl_rc = 0;
        fake_tl_submit_calls = 0;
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
    uint64_t vm_flags = 0;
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

[[maybe_unused]] bool fake_mem_alloc(void *, uint64_t size, uint64_t align, gm::native::MemDomain, uint64_t vm_flags,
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
    fb->mapped = true;
    fb->mapped_va = out_bo->gpu_va;
    fb->mapped_size = fb->size;
    g_kms_to_bo[fb->kms] = fb;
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

[[maybe_unused]] void fake_mem_free(void *, gm::native::NativeBo *bo) {
    auto *fb = static_cast<FakeBo *>(bo->bo_opaque);
    if (!fb) {
        *bo = {};
        return;
    }
    g_kms_to_bo.erase(fb->kms);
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

int acd_kext_set_service_class(const char *cls) {
    g_fault.last_service_class = cls ? cls : "";
    return 0;
}

int ac_drm_device_initialize(int, bool, uint32_t *maj, uint32_t *min,
                             struct ac_drm_device **dev) {
    g_fault.service_class_before_dev_init = g_fault.last_service_class;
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
bool ac_drm_darwin_has_sdma_timeline(struct ac_drm_device *) {
    return g_fault.supports_sdma_timeline;
}
struct acd_kext *ac_drm_darwin_kext(struct ac_drm_device *, uint32_t *) {
    static int s_dummy_kext = 0;
    return g_fault.fake_tl_submit_enabled ? reinterpret_cast<struct acd_kext *>(&s_dummy_kext)
                                          : nullptr;
}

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
                        uint64_t addr, uint64_t flags, uint32_t ops) {
    auto it = g_kms_to_bo.find(kms);
    FakeBo *fb = (it != g_kms_to_bo.end()) ? it->second : nullptr;
    if (ops == AMDGPU_VA_OP_MAP) {
        ++g_fault.live_maps;
        g_fault.last_map_vm_flags = flags;
        if (fb) {
            fb->mapped_va = addr;
            fb->mapped_size = size;
            fb->vm_flags = flags;
            fb->mapped = true;
        }
    } else if (ops == AMDGPU_VA_OP_REPLACE) {
        if (g_fault.fail_va_replace) return -22;
        for (auto &[handle, bo] : g_kms_to_bo)
            if (handle != kms && bo->mapped && bo->mapped_va == addr) bo->mapped = false;
        g_fault.last_replace_va = addr;
        g_fault.last_replace_kms = kms;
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
                                      const struct rdna4n_timeline_dep *, uint32_t num_waits,
                                      const struct rdna4n_timeline_dep *, uint32_t num_signals,
                                      uint64_t, struct rdna4n_cs_timeline_out *out) {
    if (g_fault.fake_tl_submit_enabled) {
        if (!plan || !plan->ibs || plan->n_ibs == 0u || !out)
            return -22;
        if (plan->ibs[0].ip_type == AMDGPU_HW_IP_DMA && g_fault.fake_sdma_tl_rc != 0)
            return g_fault.fake_sdma_tl_rc;
        ++g_fault.fake_tl_submit_calls;
        g_fault.fake_tl_last_wait_count = num_waits;
        g_fault.fake_tl_last_signal_count = num_signals;
        g_fault.fake_tl_last_ring_mask = plan->ring_mask;
        g_fault.fake_tl_last_ip_type = plan->ibs[0].ip_type;
        out->seqno = g_fault.fake_tl_return_deferred ? 0ull : g_fault.fake_tl_return_seq;
        return 0;
    }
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
    ++g_fault.gang_submit_calls;
    g_fault.last_gang_waits.assign(waits, waits + num_waits);
    g_fault.last_gang_signals.assign(signals, signals + num_signals);
    g_fault.last_ace_scratch_va = 0ull;
    g_fault.last_ace_tmpring = 0u;
    g_fault.last_gfx_scratch_va = 0ull;
    g_fault.last_gfx_tmpring = 0u;
    g_fault.last_gfx_saw_spi_tmpring = false;

    auto find_ib_bo = [](const struct rdna4n_cs_ib &ib) -> FakeBo * {
        for (const auto &kv : g_kms_to_bo) {
            FakeBo *fb = kv.second;
            if (!fb || !fb->mapped || !fb->cpu || fb->mapped_size < ib.ib_bytes)
                continue;
            if (ib.va_start >= fb->mapped_va &&
                ib.va_start - fb->mapped_va <= fb->mapped_size - ib.ib_bytes) {
                return fb;
            }
        }
        return nullptr;
    };

    if (FakeBo *gfx_bo = find_ib_bo(plan->ibs[0])) {
        const uint32_t *words = reinterpret_cast<const uint32_t *>(
            static_cast<const uint8_t *>(gfx_bo->cpu) + (plan->ibs[0].va_start - gfx_bo->mapped_va));
        const uint32_t nwords = plan->ibs[0].ib_bytes / 4u;
        uint32_t g_lo = 0u, g_hi = 0u, g_tmp = 0u;
        bool g_got_lo = false, g_got_hi = false, g_got_tmp = false;
        for (uint32_t pos = 0u; pos < nwords; ) {
            const uint32_t hdr = words[pos];
            if (hdr == GM_NATIVE_PM4_PKT3_NOP1) { ++pos; continue; }
            if ((hdr >> 30u) != GM_NATIVE_PM4_TYPE3) break;
            const uint32_t op = (hdr >> 8u) & 0xFFu;
            const uint32_t cnt = ((hdr >> 16u) & 0x3FFFu) + 1u;
            if (pos + 1u + cnt > nwords) break;
            if (op == GM_NATIVE_PM4_OP_SET_CONTEXT_REG && cnt >= 2u) {
                const uint32_t base_off = words[pos + 1u];
                for (uint32_t j = 0u; j + 1u < cnt; ++j) {
                    const uint32_t addr = GM_NATIVE_GFX12_CONTEXT_REG_BASE + ((base_off + j) << 2u);
                    const uint32_t val = words[pos + 2u + j];
                    if (addr == GM_NATIVE_R_0286E8_SPI_TMPRING_SIZE) {
                        g_tmp = val; g_got_tmp = true;
                        if (val != 0u) g_fault.last_gfx_saw_spi_tmpring = true;
                    } else if (addr == GM_NATIVE_R_0286E8_SPI_TMPRING_SIZE + 4u) {
                        g_lo = val; g_got_lo = true;
                    } else if (addr == GM_NATIVE_R_0286E8_SPI_TMPRING_SIZE + 8u) {
                        g_hi = val; g_got_hi = true;
                    }
                }
            }
            pos += 1u + cnt;
        }
        if (g_got_lo && g_got_hi && g_got_tmp && g_tmp != 0u) {
            g_fault.last_gfx_scratch_va = (static_cast<uint64_t>(g_lo) << 8u) |
                                          (static_cast<uint64_t>(g_hi & 0xFFu) << 40u);
            g_fault.last_gfx_tmpring = g_tmp;
        }
    }

    if (FakeBo *ace_bo = find_ib_bo(plan->ibs[1])) {
        const uint32_t *words = reinterpret_cast<const uint32_t *>(
            static_cast<const uint8_t *>(ace_bo->cpu) + (plan->ibs[1].va_start - ace_bo->mapped_va));
        const uint32_t nwords = plan->ibs[1].ib_bytes / 4u;
        uint32_t lo = 0u, hi = 0u, tmpring = 0u;
        bool got_lo = false, got_hi = false, got_tmp = false;
        for (uint32_t pos = 0u; pos < nwords; ) {
            const uint32_t hdr = words[pos];
            if (hdr == GM_NATIVE_PM4_PKT3_NOP1) { ++pos; continue; }
            if ((hdr >> 30u) != GM_NATIVE_PM4_TYPE3) break;
            const uint32_t op = (hdr >> 8u) & 0xFFu;
            const uint32_t cnt = ((hdr >> 16u) & 0x3FFFu) + 1u;
            if (pos + 1u + cnt > nwords) break;
            if (op == GM_NATIVE_PM4_OP_SET_SH_REG && cnt >= 2u) {
                const uint32_t base_off = words[pos + 1u];
                for (uint32_t j = 0u; j + 1u < cnt; ++j) {
                    const uint32_t addr = GM_NATIVE_GFX12_SH_REG_BASE + ((base_off + j) << 2u);
                    if (addr == GM_NATIVE_R_00B840_COMPUTE_DISPATCH_SCRATCH_BASE_LO) {
                        lo = words[pos + 2u + j]; got_lo = true;
                    } else if (addr == GM_NATIVE_R_00B844_COMPUTE_DISPATCH_SCRATCH_BASE_HI) {
                        hi = words[pos + 2u + j]; got_hi = true;
                    } else if (addr == GM_NATIVE_R_00B860_COMPUTE_TMPRING_SIZE) {
                        tmpring = words[pos + 2u + j]; got_tmp = true;
                    }
                }
            }
            pos += 1u + cnt;
        }
        if (got_lo && got_hi && got_tmp) {
            g_fault.last_ace_scratch_va = (static_cast<uint64_t>(lo) << 8u) |
                                          (static_cast<uint64_t>(hi & 0xFFu) << 40u);
            g_fault.last_ace_tmpring = tmpring;
        }
    }

    if (g_fault.gang_fail_gfx_rc != 0) {
        const uint64_t cseq = g_fault.next_submit_seq++;
        out->seqno = 0ull;
        *out_comp_seqno = cseq;
        return g_fault.gang_fail_gfx_rc;
    }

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
    if (!g_fault.submit_ok || g_fault.fail_wait_seqno) {
        if (busy) *busy = true;
        return g_fault.fail_wait_seqno ? -62 /* -ETIME */ : -38;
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
                          struct drm_amdgpu_cs_chunk *, uint64_t *seqno) {
    if (!g_fault.fake_sdma_submit_ok) {
        return g_fault.fake_sdma_submit_rc;
    }
    ++g_fault.sdma_const_fill_submits;
    const uint64_t s = ++g_fault.next_submit_seq;
    g_fault.last_submitted_seq = s;
    if (seqno) *seqno = s;
    return 0;
}

int ac_drm_cs_query_fence_status(struct ac_drm_device *, uint32_t, uint32_t, uint32_t,
                                 uint32_t, uint64_t, uint64_t, uint64_t, uint32_t *expired) {
    if (!g_fault.fake_sdma_submit_ok) {
        return -38;
    }
    if (expired) *expired = 1u;
    return 0;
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
    if (g_fault.fake_meta_compile_ok) {
        s.ok = true;
        s.code = {0xBF9F0000u};
        s.exec_size = 4u;
        s.wave_size = 64u;
        s.num_user_sgprs = 6u;
        s.config.num_vgprs = 4u;
        s.config.num_sgprs = 16u;
        return s;
    }
    s.error = "stub";
    return s;
}
gm_aco_compiled_shader gm_meta_compile_buffer_fill(enum radeon_family,
                                                   const gm_meta_compile_options &) {
    gm_aco_compiled_shader s;
    if (g_fault.fake_meta_compile_ok) {
        s.ok = true;
        s.code = {0xBF9F0000u};
        s.exec_size = 4u;
        s.wave_size = 64u;
        s.num_user_sgprs = 5u;
        s.config.num_vgprs = 4u;
        s.config.num_sgprs = 16u;
        return s;
    }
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
gm_aco_compiled_shader gm_meta_compile_icb_expand_draw(enum radeon_family,
                                                       const gm_meta_compile_options &) {
    gm_aco_compiled_shader s;
    s.error = "stub";
    return s;
}

namespace nm::air {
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
NmAirNirOutput lower_air_to_nir(const NmAirCompilerOptions &, const AirModule &,
                                const AirEntryPointMeta &, const NmAirLoweringOptions &) {
    return {};
}
bool parse_mtlb(const uint8_t *, size_t, bool, MtlbArchive &, std::string &e) {
    e = "stub"; return false;
}
} // namespace nm::air

namespace gm::native {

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

bool prepare_timeline_deps(const std::vector<NativeTimelineSubmitWait> &waits,
                           const std::vector<NativeTimelineSubmitSignal> &signals,
                           std::vector<NativeTimelineDep> &out_waits,
                           std::vector<NativeTimelineDep> &out_signals,
                           uint32_t *out_elided_waits,
                           std::string &out_error) {
    out_waits.clear();
    out_signals.clear();
    uint32_t elided = 0u;
    for (const auto &w : waits) {
        if (!w.event || !w.event->is_valid() || w.event->is_poisoned()) {
            out_error = "invalid/poisoned wait event";
            return false;
        }
        if (w.event->completed_seq() >= w.value) {
            ++elided;
            continue;
        }
        out_waits.push_back(w.event->make_dep(w.value, w.flags));
    }
    for (const auto &s : signals) {
        if (!s.event || !s.event->is_valid() || s.event->is_poisoned()) {
            out_error = "invalid/poisoned signal event";
            return false;
        }
        out_signals.push_back(s.event->make_dep(s.value, s.flags));
    }
    if (out_elided_waits) *out_elided_waits = elided;
    return true;
}

bool submit_with_timelines(const NativeTimelineBackendOps &, uint32_t, const NativeSubmitIb *,
                           uint32_t, const std::vector<NativeTimelineSubmitWait> &waits,
                           const std::vector<NativeTimelineSubmitSignal> &, uint64_t,
                           NativeTimelineSubmitOut &out, uint32_t *, std::string &e) {
    if (!g_fault.fake_tl_submit_enabled) {
        e = "stub";
        return false;
    }
    ++g_fault.fake_tl_submit_calls;
    g_fault.fake_tl_last_wait_count = waits.size();
    out = {};
    out.seqno = g_fault.fake_tl_return_deferred ? 0ull : g_fault.fake_tl_return_seq;
    return true;
}

NativeTimelineBackendOps make_darwin_timeline_backend(void *) {
    NativeTimelineBackendOps ops{};
    if (g_fault.fake_tl_submit_enabled) {
        ops.submit_timeline = [](void *, uint32_t, const NativeSubmitIb *, uint32_t,
                                 const NativeTimelineDep *, uint32_t,
                                 const NativeTimelineDep *, uint32_t,
                                 uint64_t, NativeTimelineSubmitOut *o) -> int {
            if (o) o->seqno = 0ull;
            return 0;
        };
    }
    return ops;
}
NativeTimelineRoPage::~NativeTimelineRoPage() = default;
bool NativeTimelineRoPage::attach(const NativeTimelineBackendOps &) { return false; }
bool NativeTimelineRoPage::attach_raw(const void *p, size_t sz) {
    if (!p || sz < sizeof(rdna4n_timeline_ro_page)) return false;
    const auto *rp = static_cast<const rdna4n_timeline_ro_page *>(p);
    if (rp->magic != RDNA4N_TIMELINE_RO_MAGIC || rp->version != RDNA4N_TIMELINE_RO_VERSION)
        return false;
    page_.store(rp, std::memory_order_release);
    slot_count_.store(rp->slot_count, std::memory_order_release);
    return true;
}
void NativeTimelineRoPage::detach() {
    page_.store(nullptr, std::memory_order_release);
    slot_count_.store(0u, std::memory_order_release);
}
bool NativeTimelineRoPage::try_read(uint32_t handle, uint64_t &out_value) const {
    const auto *rp = page_.load(std::memory_order_acquire);
    if (!rp || handle == 0u) return false;
    const uint32_t n = slot_count_.load(std::memory_order_acquire);
    for (uint32_t i = 0u; i < n; ++i) {
        if (static_cast<uint32_t>(rp->slots[i].handle_gen & 0xFFFFFFFFull) == handle) {
            out_value = rp->slots[i].value;
            return true;
        }
    }
    return false;
}
NativeTimelineEvent::~NativeTimelineEvent() { destroy(); }
bool NativeTimelineEvent::create(NativeTimelineBackendOps ops, uint64_t initial, bool shared,
                                 std::string &out_error) {
    if (!ops.create) { out_error = "no create op"; return false; }
    uint32_t h = 0u;
    if (ops.create(ops.ctx, initial, shared ? kTimelineCreateSharedFlag : 0u, &h) != 0 || h == 0u) {
        out_error = "create failed"; return false;
    }
    ops_ = ops; handle_ = h; shared_ = shared; valid_ = true;
    poisoned_.store(false, std::memory_order_release);
    cached_observed_.store(initial, std::memory_order_release);
    return true;
}
void NativeTimelineEvent::destroy() {
    valid_ = false; handle_ = 0u; ro_page_.store(nullptr, std::memory_order_release);
}
uint64_t NativeTimelineEvent::completed_seq() const {
    uint64_t cur = cached_observed_.load(std::memory_order_acquire);
    if (const auto *ro = ro_page_.load(std::memory_order_acquire)) {
        uint64_t rv = 0ull;
        if (ro->try_read(handle_, rv) && rv > cur) cur = rv;
    }
    return cur;
}
NativeTimelineDep NativeTimelineEvent::make_dep(uint64_t value, uint32_t flags) const {
    return NativeTimelineDep{handle_, flags, value};
}
TimelineWaitStatus NativeTimelineEvent::wait(uint64_t target_value, uint64_t timeout_ns,
                                             uint64_t *out_observed) {
    if (!valid_ || !ops_.wait) return TimelineWaitStatus::Invalid;
    bool sat = false;
    uint64_t obs = 0ull;
    const int r = ops_.wait(ops_.ctx, handle_, target_value, timeout_ns, &sat, &obs);
    if (out_observed) *out_observed = obs;
    if (r == 0 && sat) {
        note_observed(obs >= target_value ? obs : target_value);
        return TimelineWaitStatus::Satisfied;
    }
    return r == -62 ? TimelineWaitStatus::Timeout : TimelineWaitStatus::Error;
}
void NativeTimelineEvent::note_observed(uint64_t observed_value) {
    uint64_t cur = cached_observed_.load(std::memory_order_acquire);
    while (observed_value > cur) {
        if (cached_observed_.compare_exchange_weak(cur, observed_value,
                                                   std::memory_order_acq_rel,
                                                   std::memory_order_acquire)) {
            break;
        }
    }
}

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
        /* The GPU faults on the first instruction if the kernel maps shader code without EXECUTABLE. */
        g_fault.reset_scenario();
        NativeComputeRunner runner;
        check(runner.init(err), "Code memory: runner init");
        const auto executable = [](uint64_t va, uint64_t bytes) {
            for (const auto &[handle, bo] : g_kms_to_bo)
                if (bo->mapped && va >= bo->mapped_va && va + bytes <= bo->mapped_va + bo->mapped_size)
                    return (bo->vm_flags & AMDGPU_VM_PAGE_EXECUTABLE) != 0ull &&
                           (bo->vm_flags & AMDGPU_VM_PAGE_READABLE) != 0ull &&
                           (bo->vm_flags & AMDGPU_VM_MTYPE_UC) == AMDGPU_VM_MTYPE_UC;
            return false;
        };
        for (const size_t words : {size_t(16), size_t(2u << 20)}) { /* the second needs a new chunk */
            const std::vector<uint32_t> code(words, 0xBF810000u);
            gm::native::NativeShaderUploadDesc desc{};
            desc.code = code.data();
            desc.code_dwords = code.size();
            NativeCompiledKernel kernel;
            check(runner.upload_compiled_shader(desc, kernel, err), "Code memory: upload");
            check(executable(kernel.code_va, words * 4u), "Code memory: mapped executable");
        }
        runner.shutdown();
        check(g_fault.all_balanced(), "Code memory: released");
    }
    {
        /* Non-WindowServer processes must select GarnetAccelerator before opening GRNT so
         * Seatbelt routes them through IOAccelGarnetSubmitter instead of IOAccelGarnetNativeClient. */
        check(std::strcmp(gm::native::native_darwin_service_class(true), "GarnetDriver") == 0,
              "Service class: WindowServer uses GarnetDriver");
        check(std::strcmp(gm::native::native_darwin_service_class(false), "GarnetAccelerator") == 0,
              "Service class: non-WS uses GarnetAccelerator");
        {
            std::vector<std::pair<std::string, std::string>> env_writes;
            auto capture = [](void *ctx, const char *k, const char *v) {
                static_cast<std::vector<std::pair<std::string, std::string>> *>(ctx)
                    ->emplace_back(k, v);
            };
            check(gm::native::apply_native_triage_bootargs(nullptr, capture, &env_writes) == 0u,
                  "Triage bootargs: null input no-op");
            check(gm::native::apply_native_triage_bootargs(
                      "-v xgarnet-metal-binning=0 garnet-metal-binning=01 garnet-metal-binning=0 "
                      "garnet-metal-binning=1 garnet-metal-dcc=0 garnet-metal-sync-submit=1 "
                      "garnet-metal-vram-cache=0 garnet-metal-coalesce=0",
                      capture, &env_writes) == 4u,
                  "Triage bootargs: exact match + last-token-wins");
            check(env_writes.size() == 4u &&
                      env_writes[0] == std::make_pair(std::string("GARNET_NATIVE_NO_DCC"), std::string("1")) &&
                      env_writes[1] == std::make_pair(std::string("GARNET_NATIVE_SYNC_SUBMIT"), std::string("1")) &&
                      env_writes[2] == std::make_pair(std::string("GARNET_NO_IOACCEL_VRAM_CACHE"), std::string("1")) &&
                      env_writes[3] == std::make_pair(std::string("GARNET_NO_RENDER_COALESCE"), std::string("1")),
                  "Triage bootargs: expected env key/value mapping");
            env_writes.clear();
            check(gm::native::apply_native_triage_bootargs(
                      "garnet-metal-binning=0 garnet-metal-hiz=0 "
                      "garnet-metal-async-commit=0 garnet-metal-async-render=0",
                      capture, &env_writes) == 4u &&
                      env_writes[0] == std::make_pair(std::string("GARNET_NATIVE_HW_BINNING"), std::string("0")) &&
                      env_writes[1] == std::make_pair(std::string("GARNET_NATIVE_HIZ"), std::string("0")) &&
                      env_writes[2] == std::make_pair(std::string("GARNET_NATIVE_ASYNC_COMMIT"), std::string("0")) &&
                      env_writes[3] == std::make_pair(std::string("GARNET_NATIVE_ASYNC_RENDER"), std::string("0")),
                  "Triage bootargs: binning/hiz/async switches map cleanly");
        }
        g_fault.reset_scenario();
        g_fault.last_service_class.clear();
        g_fault.service_class_before_dev_init.clear();
        {
            NativeComputeRunner r;
            check(r.init(err), "Compute: init selects service class before dev_init");
            check(g_fault.service_class_before_dev_init == "GarnetAccelerator",
                  "Compute: GarnetAccelerator selected before ac_drm_device_initialize");
            r.shutdown();
        }
        check(g_fault.all_balanced(), "Compute: balanced after service class check");
        g_fault.reset_scenario();
        g_fault.last_service_class.clear();
        g_fault.service_class_before_dev_init.clear();
        {
            NativeGfxRunner g;
            check(g.init(0ull, err), "Gfx: init selects service class before dev_init");
            check(g_fault.service_class_before_dev_init == "GarnetAccelerator",
                  "Gfx: GarnetAccelerator selected before ac_drm_device_initialize");
            g.shutdown();
        }
        check(g_fault.all_balanced(), "Gfx: balanced after service class check");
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
            check(!g.init(0ull, err), "Gfx: init fails on dangling ac_drm_device_initialize");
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
            check(!g.init(0ull, err), "Gfx: init fails when ac_query_gpu_info fails (hung GPU)");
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
            check(!g.init(0ull, err), label);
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
            check(g.init(0ull, err) && g.is_initialized(), "Gfx: full init succeeds");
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

        /* Above the size of one kernel allocation: several, behind one address range. */
        const int bos0 = g_fault.live_bos, vas0 = g_fault.live_vas, maps0 = g_fault.live_maps;
        NativeBuffer wide{};
        g_fault.fail_bo_alloc_at = g_fault.bo_alloc_seq + 3; /* one piece has to shrink */
        check(r.alloc_private_buffer(5ull << 30, wide, err) && wide.size == 5ull << 30 && wide.is_vram && !wide.cpu,
              "RunnerFixes: 5 GiB private buffer allocates");
        check(g_fault.live_bos - bos0 == 3 + 34 && g_fault.live_vas - vas0 == 1 &&
                  g_fault.live_maps - maps0 == g_fault.live_bos - bos0,
              "RunnerFixes: large buffer pieces share one address range");
        r.free_buffer(wide);
        g_fault.fail_bo_alloc_at = -1;
        check(g_fault.live_bos == bos0 && g_fault.live_vas == vas0 && g_fault.live_maps == maps0,
              "RunnerFixes: large buffer frees every piece");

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
        check(g.init(0ull, err), "RunnerFixes: GFX runner init succeeds");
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

    /* Gang RenderPass: ACE task scratch sizing/emission + timeline waits/signals forwarding. */
    {
        using gm::native::NativeGfxDrawCall;
        using gm::native::NativeGfxDrawKind;
        using gm::native::NativeGfxRenderPassSpec;
        using gm::native::NativeGfxRunner;
        using gm::native::NativeTimelineBackendOps;
        using gm::native::NativeTimelineEvent;
        using gm::native::NativeTimelineRoPage;

        g_fault.reset_scenario();
        g_fault.submit_ok = true;
        NativeGfxRunner g;
        check(g.init(0ull, err) && g.is_initialized(), "GangTL: GFX runner init succeeds");

        alignas(4096) rdna4n_timeline_ro_page ro_raw{};
        ro_raw.magic = RDNA4N_TIMELINE_RO_MAGIC;
        ro_raw.version = RDNA4N_TIMELINE_RO_VERSION;
        ro_raw.slot_count = RDNA4N_TIMELINE_RO_MAX_SLOTS;
        ro_raw.slots[0].handle_gen = 501ull | (1ull << 32);
        ro_raw.slots[0].value = 10ull; /* satisfied wait for target 7 */
        ro_raw.slots[1].handle_gen = 502ull | (1ull << 32);
        ro_raw.slots[1].value = 2ull;  /* unsatisfied wait for target 5 */
        ro_raw.slots[2].handle_gen = 503ull | (1ull << 32);
        ro_raw.slots[2].value = 0ull;  /* signal target 9 */
        NativeTimelineRoPage ro_page;
        check(ro_page.attach_raw(&ro_raw, sizeof(ro_raw)), "GangTL: attach RO timeline page");

        uint32_t next_h = 501u;
        NativeTimelineBackendOps tl_ops{};
        tl_ops.ctx = &next_h;
        tl_ops.create = [](void *ctx, uint64_t, uint32_t, uint32_t *out_h) -> int {
            *out_h = (*static_cast<uint32_t *>(ctx))++;
            return 0;
        };
        tl_ops.destroy = [](void *, uint32_t) -> int { return 0; };
        NativeTimelineEvent ev_sat, ev_unsat, ev_sig;
        check(ev_sat.create(tl_ops, 0ull, false, err) &&
                  ev_unsat.create(tl_ops, 0ull, false, err) &&
                  ev_sig.create(tl_ops, 0ull, false, err),
              "GangTL: create timeline events");
        ev_sat.set_ro_page(&ro_page);
        ev_unsat.set_ro_page(&ro_page);
        ev_sig.set_ro_page(&ro_page);

        const auto &prof = g.gpu_profile();
        gm::native::MeshDispatchPlanRequest preq{};
        preq.has_object_stage = true;
        preq.object_threads[0] = 32u; preq.object_threads[1] = 1u; preq.object_threads[2] = 1u;
        preq.payload_bytes = 64u;
        preq.mesh_threads[0] = 32u; preq.mesh_threads[1] = 1u; preq.mesh_threads[2] = 1u;
        preq.grid_dims[0] = 2u; preq.grid_dims[1] = 1u; preq.grid_dims[2] = 1u;
        preq.max_output_vertices = 3u;
        preq.max_output_primitives = 1u;
        preq.topology = gm::native::MeshOutputTopology::Triangle;
        preq.mesh_wave32 = true;
        gm::native::MeshDispatchPlan mplan{};
        check(gm::native::plan_mesh_dispatch(&prof, preq, mplan, &err) ==
                  gm::native::MeshTessStatus::Ok && mplan.uses_task_stage,
              "GangTL: plan single-pass task+mesh");

        NativeGfxRenderPassSpec sp{};
        sp.screen_scissor = {0u, 0u, 64u, 64u};
        sp.initial_viewport = {0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f, true};
        sp.initial_scissor = {0u, 0u, 64u, 64u};
        sp.initial_raster = gm_native_gfx_default_metal_raster_state();
        sp.initial_pipeline.gs_code_va = 0x0000008001000000ull;
        sp.initial_pipeline.gs_rsrc1 = 0x10u;
        sp.initial_pipeline.gs_rsrc2 = 0x20u;
        sp.initial_pipeline.gs_wave32 = true;
        NativeGfxDrawCall d{};
        d.kind = NativeGfxDrawKind::MeshDirect;
        d.has_mesh_plan = true;
        d.special().mesh_plan = mplan;
        d.has_task_shader = true;
        d.special().task_shader.code_va = 0x0000008001020000ull;
        d.special().task_shader.rsrc1 = 0x30u;
        d.special().task_shader.rsrc2 = 0x40u;
        d.special().task_shader.scratch_bytes_per_wave = 512u;
        d.special().task_shader.threads_x = 32u;
        d.special().task_shader.threads_y = 1u;
        d.special().task_shader.threads_z = 1u;
        d.special().task_shader.wave32 = true;
        d.special().task_grid_dims[0] = 2u;
        d.special().task_grid_dims[1] = 1u;
        d.special().task_grid_dims[2] = 1u;
        sp.draws.push_back(d);
        sp.waits = {{&ev_sat, 7ull, 0u}, {&ev_unsat, 5ull, 0u}};
        sp.signals = {{&ev_sig, 9ull, 0u}};

        uint32_t exp_tmpring = 0u;
        uint64_t exp_bytes = 0ull;
        check(gm_native_derive_scratch_tmpring_size(
                  &prof, prof.max_scratch_waves,
                  gm_native_align_scratch_bytes_per_wave(&prof, 512u),
                  &exp_tmpring, &exp_bytes),
              "GangTL: derive expected ACE task TMPRING_SIZE");

        /* 1. Unsatisfied wait or non-empty signal on Task+Mesh gang MUST fail closed
         * (prevents Mesa serial link_dep deadlock on bounded 1024-entry task ring). */
        sp.waits = {{&ev_sat, 7ull, 0u}, {&ev_unsat, 5ull, 0u}};
        sp.signals = {};
        uint64_t gseq = 0ull;
        const auto gr_unsat = g.submit_async(sp, gseq);
        check(!gr_unsat.ok && g_fault.gang_submit_calls == 0,
              "GangTL: unsatisfied wait on Task+Mesh gang fails closed without submit");

        sp.waits = {{&ev_sat, 7ull, 0u}};
        sp.signals = {{&ev_sig, 9ull, 0u}};
        const auto gr_sig = g.submit_async(sp, gseq);
        check(!gr_sig.ok && g_fault.gang_submit_calls == 0,
              "GangTL: non-empty signal on Task+Mesh gang fails closed without submit");

        /* 2. RO-elided already-satisfied wait + empty signals submits via concurrent gang path,
         * with dedicated ACE task_scratch_bo_ while GFX keeps SPI_TMPRING_SIZE==0. */
        sp.waits = {{&ev_sat, 7ull, 0u}};
        sp.signals = {};
        const auto gr = g.submit_async(sp, gseq);
        check(gr.ok && gseq != 0ull && gr.comp_seqno != 0ull,
              "GangTL: gang submit with RO-elided wait + task scratch succeeds");
        check(g_fault.gang_submit_calls == 1 &&
                  g_fault.last_ace_tmpring == exp_tmpring &&
                  g_fault.last_ace_scratch_va != 0ull &&
                  (g_fault.last_ace_scratch_va & 0xFFull) == 0ull &&
                  !g_fault.last_gfx_saw_spi_tmpring,
              "GangTL: ACE emits task scratch regs while GFX keeps SPI_TMPRING_SIZE==0");
        check(g_fault.last_gang_waits.empty() && g_fault.last_gang_signals.empty(),
              "GangTL: RO-page satisfied wait elided to empty concurrent gang deps");
        const uint64_t ace_only_va = g_fault.last_ace_scratch_va;

        /* 3. Concurrent GFX + ACE scratch MUST use strictly separate base VAs + TMPRINGs. */
        NativeGfxRenderPassSpec sp_both = sp;
        sp_both.waits.clear();
        sp_both.required_scratch_bytes_per_wave = 256u;
        uint32_t exp_gfx_tmpring = 0u;
        uint64_t exp_gfx_bytes = 0ull;
        check(gm_native_derive_scratch_tmpring_size(
                  &prof, prof.max_scratch_waves,
                  gm_native_align_scratch_bytes_per_wave(&prof, 256u),
                  &exp_gfx_tmpring, &exp_gfx_bytes),
              "GangTL: derive expected GFX SPI_TMPRING_SIZE");
        uint64_t gseq_both = 0ull;
        const auto gr_both = g.submit_async(sp_both, gseq_both);
        check(gr_both.ok && g_fault.last_gfx_saw_spi_tmpring &&
                  g_fault.last_gfx_scratch_va != 0ull &&
                  g_fault.last_ace_scratch_va == ace_only_va &&
                  g_fault.last_gfx_scratch_va != g_fault.last_ace_scratch_va &&
                  g_fault.last_gfx_tmpring == exp_gfx_tmpring &&
                  g_fault.last_ace_tmpring == exp_tmpring,
              "GangTL: concurrent GFX + ACE scratch use distinct base VAs and TMPRINGs");

        /* 4. Unconfirmed partial gang failure MUST pin IB ring slot and expose comp_seqno. */
        const uint32_t slots_before = g.in_flight_slots();
        g_fault.gang_fail_gfx_rc = -5;
        g_fault.fail_wait_seqno = true;
        uint64_t gseq_pin = 0ull;
        NativeGfxRenderPassSpec sp_pin = sp;
        sp_pin.waits.clear();
        const auto gr_pin = g.submit_async(sp_pin, gseq_pin);
        check(!gr_pin.ok && gr_pin.comp_seqno != 0ull && gr_pin.retirement_unconfirmed &&
                  g.in_flight_slots() == slots_before + 1u,
              "GangTL: unconfirmed partial gang failure pins IB slot and exposes comp_seqno");
        g_fault.gang_fail_gfx_rc = 0;
        g_fault.fail_wait_seqno = false;

        g_fault.gpu_completed_seq = g_fault.next_submit_seq;
        ev_sat.destroy();
        ev_unsat.destroy();
        ev_sig.destroy();
        ro_page.detach();
        g.shutdown();
        check(g_fault.all_balanced(), "GangTL: balanced after shutdown");
    }

    /* Non-task DEFERRED timeline submit (seqno==0) guard tests. */
    {
        using gm::native::NativeGfxRenderPassSpec;
        using gm::native::NativeGfxRunner;
        using gm::native::NativeTimelineBackendOps;
        using gm::native::NativeTimelineEvent;

        g_fault.reset_scenario();
        g_fault.submit_ok = true;
        g_fault.fake_tl_submit_enabled = true;
        NativeGfxRunner g;
        check(g.init(0ull, err) && g.is_initialized(), "DeferredTL: GFX runner init succeeds");

        static bool s_wait_ok = false;
        uint32_t next_h = 1u;
        NativeTimelineBackendOps tops{};
        tops.ctx = &next_h;
        tops.create = [](void *ctx, uint64_t, uint32_t, uint32_t *oh) -> int {
            *oh = (*static_cast<uint32_t *>(ctx))++;
            return 0;
        };
        tops.destroy = [](void *, uint32_t) -> int { return 0; };
        tops.query = [](void *, uint32_t, uint64_t *ov, uint64_t *of) -> int {
            if (ov) *ov = 0ull;
            if (of) *of = 0ull;
            return 0;
        };
        tops.signal = [](void *, uint32_t, uint64_t v, uint64_t *on) -> int {
            if (on) *on = v;
            return 0;
        };
        tops.wait = [](void *, uint32_t, uint64_t v, uint64_t, bool *sat, uint64_t *obs) -> int {
            if (!s_wait_ok) {
                if (sat) *sat = false;
                return -62;
            }
            if (sat) *sat = true;
            if (obs) *obs = v;
            return 0;
        };
        NativeTimelineEvent ev_w, ev_s;
        check(ev_w.create(tops, 0ull, false, err) && ev_s.create(tops, 0ull, false, err),
              "DeferredTL: create events");

        NativeGfxRenderPassSpec sp{};
        sp.screen_scissor = {0u, 0u, 64u, 64u};
        sp.initial_viewport = {0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f, true};
        sp.initial_scissor = {0u, 0u, 64u, 64u};
        sp.initial_raster = gm_native_gfx_default_metal_raster_state();
        sp.initial_pipeline.gs_code_va = 0x0000008001000000ull;
        sp.initial_pipeline.ps_code_va = 0x0000008001001000ull;
        sp.initial_pipeline.gs_rsrc1 = 0x10u;
        sp.initial_pipeline.ps_rsrc1 = 0x20u;

        /* a) Wait-only (empty signals): unsatisfied wait drains on CPU before submit -> 0 waits sent. */
        s_wait_ok = true;
        g_fault.fake_tl_return_deferred = false;
        g_fault.fake_tl_return_seq = 0x4321ull;
        sp.waits = {{&ev_w, 3ull, 0u}};
        sp.signals = {};
        uint64_t dseq = 0ull;
        const auto dr_wo = g.submit_async(sp, dseq);
        check(dr_wo.ok && dseq == 0x4321ull && g_fault.fake_tl_last_wait_count == 0u,
              "DeferredTL: wait-only drains on CPU before submit and gets real seqno");
        g_fault.gpu_completed_seq = dseq;

        /* b) Deferred (seqno==0) with unconfirmed signal pins slot and fails closed. */
        s_wait_ok = false;
        g_fault.fake_tl_return_deferred = true;
        sp.waits = {};
        sp.signals = {{&ev_s, 5ull, 0u}};
        const uint32_t before_pin = g.in_flight_slots();
        const auto dr_pin = g.submit_async(sp, dseq);
        check(!dr_pin.ok && dr_pin.retirement_unconfirmed &&
                  g.in_flight_slots() == before_pin + 1u,
              "DeferredTL: unconfirmed deferred submit pins IB slot and fails closed");

        /* c) Deferred (seqno==0) with confirmed signal releases slot cleanly. */
        s_wait_ok = true;
        const uint32_t before_ok = g.in_flight_slots();
        const auto dr_ok = g.submit_async(sp, dseq);
        check(dr_ok.ok && !dr_ok.retirement_unconfirmed && dseq == 0ull &&
                  g.in_flight_slots() == before_ok,
              "DeferredTL: confirmed deferred submit waits signal and releases slot");

        ev_w.destroy();
        ev_s.destroy();
        g.shutdown();
        check(g_fault.all_balanced(), "DeferredTL: balanced after shutdown");
    }

    /* 24. NativeComputeRunner + PureVramRecyclePool integration + Shared(DefaultCache) placement. */
    {
        using namespace gm::native;
        g_fault = {};
        /* 24a. Placement matrix (Issue #21). */
        const auto sd_full = choose_memory_placement(
            BarClass::FullBar, StorageMode::Shared, CpuCacheMode::DefaultCache, false);
        const auto sd_small = choose_memory_placement(
            BarClass::SmallBar, StorageMode::Shared, CpuCacheMode::DefaultCache, false);
        const auto swc_full = choose_memory_placement(
            BarClass::FullBar, StorageMode::Shared, CpuCacheMode::WriteCombined, false);
        const auto swc_small = choose_memory_placement(
            BarClass::SmallBar, StorageMode::Shared, CpuCacheMode::WriteCombined, false);
        const auto mg_full = choose_memory_placement(
            BarClass::FullBar, StorageMode::Managed, CpuCacheMode::DefaultCache, false);
        const auto mg_small = choose_memory_placement(
            BarClass::SmallBar, StorageMode::Managed, CpuCacheMode::DefaultCache, false);
        const auto pr_small = choose_memory_placement(
            BarClass::SmallBar, StorageMode::Private, CpuCacheMode::DefaultCache, false);
        check(sd_full.valid && sd_full.domain == MemDomain::Gtt &&
                  sd_small.valid && sd_small.domain == MemDomain::Gtt,
              "Placement: Shared(DefaultCache) lands in HOST_CACHED GTT on Full-BAR & Small-BAR");
        check(swc_full.valid && swc_full.domain == MemDomain::Vram &&
                  swc_small.valid && swc_small.domain == MemDomain::Gtt,
              "Placement: Shared(WriteCombined) lands in Full-BAR VRAM / Small-BAR GTT");
        check(mg_full.valid && mg_full.domain == MemDomain::Vram &&
                  mg_small.valid && mg_small.domain == MemDomain::Gtt,
              "Placement: Managed lands in Full-BAR VRAM / Small-BAR GTT");
        check(pr_small.valid && pr_small.domain == MemDomain::Vram && !pr_small.cpu_mapped,
              "Placement: Private always lands in unmapped VRAM");

        /* 24b. Runner recycle pool: same-owner hit, cross-owner SDMA zero, exclusions, OOM flush, shutdown 0 leak. */
        NativeComputeRunner r;
        std::string err;
        check(r.init(err), "RecyclePool: runner init");
        NativeBuffer b1{};
        check(r.alloc_buffer(65536ull, false, b1, err, 42ull), "RecyclePool: alloc GTT buf owner 42");
        const int allocs_after_b1 = g_fault.bo_alloc_seq;
        r.free_buffer(b1);
        NativeBuffer b2{};
        check(r.alloc_buffer(65536ull, false, b2, err, 42ull), "RecyclePool: re-alloc GTT buf owner 42");
        check(g_fault.bo_alloc_seq == allocs_after_b1 && r.recycle_pool_stats().same_owner_hits >= 1u,
              "RecyclePool: same-owner reuse skips ac_drm_bo_alloc");
        r.free_buffer(b2);

        /* Cross-owner Private VRAM reuse runs Compute meta_buffer_fill(0) without touching SDMA slots. */
        g_fault.submit_ok = true;
        g_fault.fake_meta_compile_ok = true;
        g_fault.fake_sdma_submit_ok = false;
        g_fault.fake_sdma_submit_rc = -12;
        g_fault.gpu_completed_seq = UINT64_MAX;
        NativeBuffer p1{};
        check(r.alloc_private_buffer(65536ull, p1, err, 100ull), "RecyclePool: alloc Private VRAM owner 100");
        const int allocs_after_p1 = g_fault.bo_alloc_seq;
        r.free_buffer(p1);
        NativeBuffer p2{};
        check(r.alloc_private_buffer(65536ull, p2, err, 200ull), "RecyclePool: cross-owner Private VRAM owner 200");
        check(g_fault.bo_alloc_seq == allocs_after_p1 + 1 && r.recycle_pool_stats().async_zeroes == 1u,
              "RecyclePool: a dirty Private BO is cleared in the background and not handed out");
        g_fault.peek_compute_seq = g_fault.last_submitted_seq;
        NativeBuffer p2b{};
        check(r.alloc_private_buffer(65536ull, p2b, err, 200ull) && g_fault.bo_alloc_seq == allocs_after_p1 + 1 &&
                  g_fault.sdma_const_fill_submits == 0 && r.recycle_pool_stats().cross_client_hits >= 1u,
              "RecyclePool: cross-owner Private VRAM reuse after Compute fill(0) with 0 SDMA submits");
        r.free_buffer(p2b);
        r.free_buffer(p2);
        /* Fail-closed: without a clear the memory stays in the pool instead of leaking stale VRAM. */
        g_fault.submit_ok = false;
        NativeBuffer p3{};
        const int allocs_before_p3 = g_fault.bo_alloc_seq;
        check(r.alloc_private_buffer(65536ull, p3, err, 300ull) &&
                  g_fault.bo_alloc_seq == allocs_before_p3 + 1 && r.recycle_pool_stats().async_zeroes == 1u,
              "RecyclePool: a failed Compute clear never hands out the dirty BO");
        r.free_buffer(p3);

        /* A VRAM buffer moves to host memory behind the same GPU address. */
        {
            g_fault.submit_ok = true;
            g_fault.fake_sdma_submit_ok = true;
            NativeBuffer moved{};
            check(r.alloc_buffer(262144ull, true, moved, err, 7ull) && moved.is_vram, "MoveToHost: VRAM buffer");
            const NativeBuffer before = moved;
            const int bos = g_fault.live_bos, vas = g_fault.live_vas, maps = g_fault.live_maps,
                      cpu_maps = g_fault.live_cpu_maps;
            const auto balanced = [&] {
                return g_fault.live_bos == bos && g_fault.live_vas == vas && g_fault.live_maps == maps &&
                       g_fault.live_cpu_maps == cpu_maps;
            };
            g_fault.fail_va_replace = true;
            check(!r.move_to_host_memory(moved, err) && moved.is_vram && moved.cpu == before.cpu &&
                      moved.kms_handle == before.kms_handle && balanced(),
                  "MoveToHost: a refused mapping leaves the buffer as it was");
            g_fault.fail_va_replace = false;
            g_fault.fail_bo_alloc_at = g_fault.bo_alloc_seq;
            check(!r.move_to_host_memory(moved, err) && moved.is_vram && moved.kms_handle == before.kms_handle && balanced(),
                  "MoveToHost: without host memory the buffer stays");
            g_fault.fail_bo_alloc_at = -1;
            check(r.move_to_host_memory(moved, err) && !moved.is_vram && moved.gpu_va == before.gpu_va &&
                      moved.kms_handle != before.kms_handle && moved.cpu != nullptr && moved.size == before.size,
                  "MoveToHost: new memory, same GPU address");
            check(g_fault.last_replace_va == before.gpu_va && g_fault.last_replace_kms == moved.kms_handle && balanced(),
                  "MoveToHost: the old memory and the temporary mapping are gone");
            check(!r.move_to_host_memory(moved, err), "MoveToHost: host memory does not move again");
            check(!native_buffer_is_recycle_eligible(moved), "MoveToHost: a moved buffer is not reused as VRAM");
            r.free_buffer(moved);
            check(g_fault.live_bos == bos - 1 && g_fault.live_vas == vas - 1 && g_fault.live_maps == maps - 1 &&
                      g_fault.live_cpu_maps == cpu_maps - 1, "MoveToHost: freeing releases everything");
        }

        /* Universal SDMA -> Compute fallback on -ENOMEM (-12) for fills & linear copies; -EINVAL fails closed. */
        g_fault.submit_ok = true;
        g_fault.fake_sdma_submit_ok = false;
        g_fault.fake_sdma_submit_rc = -12;
        uint64_t fb_fill_seq = 0ull, fb_copy_seq = 0ull;
        const auto fb_fill = r.run_sdma_const_fills_async({{0x200000ull, 4096ull, 0xFFFF0000u}},
                                                          1000000000ull, fb_fill_seq);
        check(fb_fill.ok && !fb_fill.is_sdma && fb_fill_seq != 0ull,
              "SdmaFallback: -ENOMEM const fill falls back to Compute with is_sdma=false");
        const auto fb_copy = r.run_sdma_copies_async({{0x200000ull, 0x300000ull, 4096ull}},
                                                     1000000000ull, fb_copy_seq);
        check(fb_copy.ok && !fb_copy.is_sdma && fb_copy_seq != 0ull,
              "SdmaFallback: -ENOMEM linear copy falls back to Compute with is_sdma=false");
        g_fault.fake_sdma_submit_rc = -22;
        uint64_t bad_seq = 0ull;
        const auto bad_fill = r.run_sdma_const_fills_async({{0x200000ull, 4096ull, 0u}},
                                                           1000000000ull, bad_seq);
        check(!bad_fill.ok, "SdmaFallback: non-slot errno (-EINVAL) fails closed");

        /* SDMA timeline deps forward through SUBMIT_TIMELINE on ACD_RING_SDMA and are
         * preserved verbatim when an -ENOSPC/-ENOTSUP submit falls back to Compute UMQ. */
        {
            uint32_t next_h = 1u;
            gm::native::NativeTimelineBackendOps tops{};
            tops.ctx = &next_h;
            tops.create = [](void *ctx, uint64_t, uint32_t, uint32_t *oh) -> int {
                *oh = (*static_cast<uint32_t *>(ctx))++;
                return 0;
            };
            tops.destroy = [](void *, uint32_t) -> int { return 0; };
            tops.query = [](void *, uint32_t, uint64_t *ov, uint64_t *of) -> int {
                if (ov) *ov = 0ull;
                if (of) *of = 0ull;
                return 0;
            };
            gm::native::NativeTimelineEvent ev_wait, ev_sig;
            check(ev_wait.create(tops, 0ull, false, err) && ev_sig.create(tops, 0ull, false, err),
                  "SdmaTimeline: create timeline events");
            g_fault.fake_tl_submit_enabled = true;
            g_fault.supports_sdma_timeline = true;
            g_fault.fake_sdma_tl_rc = 0;
            g_fault.fake_tl_submit_calls = 0;
            g_fault.fake_tl_last_wait_count = 0u;
            g_fault.fake_tl_last_signal_count = 0u;
            g_fault.fake_tl_last_ring_mask = 0u;
            g_fault.fake_tl_last_ip_type = 0u;
            g_fault.fake_tl_return_seq = (1ull << 60) | 0x77ull;
            uint64_t tseq = 0ull;
            const auto tcopy = r.run_sdma_copies_async(
                {{0x200000ull, 0x300000ull, 4096ull}}, 1000000000ull, tseq,
                {{&ev_wait, 3ull, 0u}}, {{&ev_sig, 5ull, 0u}});
            check(tcopy.ok && tcopy.is_sdma && tseq == ((1ull << 60) | 0x77ull) &&
                      g_fault.fake_tl_submit_calls == 1 &&
                      g_fault.fake_tl_last_wait_count == 1u &&
                      g_fault.fake_tl_last_signal_count == 1u &&
                      g_fault.fake_tl_last_ring_mask == (1u << ACD_RING_SDMA) &&
                      g_fault.fake_tl_last_ip_type == AMDGPU_HW_IP_DMA,
                  "SdmaTimeline: waits/signals forward via SUBMIT_TIMELINE on ACD_RING_SDMA");
            g_fault.fake_sdma_tl_rc = -28; /* -ENOSPC */
            g_fault.fake_tl_return_seq = 0x8888ull;
            uint64_t fseq = 0ull;
            const auto ftl = r.run_sdma_copies_async(
                {{0x200000ull, 0x300000ull, 4096ull}}, 1000000000ull, fseq,
                {{&ev_wait, 3ull, 0u}}, {{&ev_sig, 5ull, 0u}});
            check(ftl.ok && !ftl.is_sdma && fseq == 0x8888ull &&
                      g_fault.fake_tl_last_wait_count == 1u &&
                      g_fault.fake_tl_last_signal_count == 1u &&
                      g_fault.fake_tl_last_ip_type == AMDGPU_HW_IP_COMPUTE,
                  "SdmaTimeline: -ENOSPC falls back to Compute preserving waits/signals");
            ev_wait.destroy();
            ev_sig.destroy();
            g_fault.fake_tl_submit_enabled = false;
            g_fault.supports_sdma_timeline = false;
            g_fault.fake_sdma_tl_rc = 0;
            g_fault.fake_tl_return_seq = 0x7777ull;
        }

        /* Exclusion guards: DCC / host_import / ioaccel_vram / executable bypass pool. */
        NativeBuffer ex{};
        ex.is_pool_eligible = true;
        ex.gpu_va = 0x100000ull;
        ex.size = 65536ull;
        check(native_buffer_is_recycle_eligible(ex), "RecyclePool: clean 64K buf eligible");
        ex.has_gfx12_dcc = true;
        check(!native_buffer_is_recycle_eligible(ex), "RecyclePool: DCC buf excluded");
        ex.has_gfx12_dcc = false;
        ex.is_host_import = true;
        check(!native_buffer_is_recycle_eligible(ex), "RecyclePool: host_import buf excluded");
        ex.is_host_import = false;
        ex.is_ioaccel_vram = true;
        check(!native_buffer_is_recycle_eligible(ex), "RecyclePool: ioaccel_vram buf excluded");
        ex.is_ioaccel_vram = false;
        ex.is_executable = true;
        check(!native_buffer_is_recycle_eligible(ex), "RecyclePool: executable buf excluded");

        /* 128 MiB GTT cap + OOM flush retry. */
        check(kDefaultGttRecycleCap == 128ull * 1024ull * 1024ull,
              "RecyclePool: 128 MiB per-process GTT recycle cap");
        g_fault.fail_bo_alloc_at = g_fault.bo_alloc_seq + 1;
        NativeBuffer oom_buf{};
        check(r.alloc_buffer(131072ull, false, oom_buf, err, 300ull),
              "RecyclePool: OOM flushes cached blocks and retries once successfully");
        r.free_buffer(oom_buf);

        /* Regression: import_host_buffer translates abstract kVmFlag* to real AMDGPU_VM_PAGE_* bits. */
        alignas(4096) uint8_t host_page[4096] = {};
        NativeBuffer h_rw{};
        g_fault.last_map_vm_flags = 0ull;
        check(r.import_host_buffer(host_page, sizeof(host_page), false, h_rw, err),
              "HostImportVmFlags: RW import succeeds");
        check((g_fault.last_map_vm_flags & (AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE)) ==
                  (AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE) &&
                  (g_fault.last_map_vm_flags & 1ull) == 0ull,
              "HostImportVmFlags: RW maps real AMDGPU_VM_PAGE_READABLE|WRITEABLE (not raw kVmFlagReadable bit 0)");
        r.free_buffer(h_rw);

        NativeBuffer h_ro{};
        g_fault.last_map_vm_flags = 0ull;
        check(r.import_host_buffer(host_page, sizeof(host_page), true, h_ro, err),
              "HostImportVmFlags: RO import succeeds");
        check((g_fault.last_map_vm_flags & AMDGPU_VM_PAGE_READABLE) == AMDGPU_VM_PAGE_READABLE &&
                  (g_fault.last_map_vm_flags & AMDGPU_VM_PAGE_WRITEABLE) == 0ull &&
                  (g_fault.last_map_vm_flags & 1ull) == 0ull,
              "HostImportVmFlags: RO maps AMDGPU_VM_PAGE_READABLE without WRITEABLE or bit 0");
        r.free_buffer(h_ro);

        r.shutdown();
        check(g_fault.all_balanced(), "RecyclePool: shutdown drains pool with 0 BO/VA/map leaks");
    }

    /* 25. Detached kext session token keeps ac_drm_device alive across concurrent shutdown(). */
    {
        g_fault.reset_scenario();
        g_fault.fake_tl_submit_enabled = true;
        NativeComputeRunner r;
        check(!r.retain_kext_session(), "KextSession: null before init");
        std::string err;
        check(r.init(err), "KextSession: init succeeds");
        std::shared_ptr<void> session = r.retain_kext_session();
        const int deinit_before = g_fault.deinit_calls;
        check(session != nullptr && g_fault.live_devs == 1,
              "KextSession: retained session keeps ac_drm_device referenced");
        r.shutdown();
        check(!r.retain_kext_session() && g_fault.live_devs == 1 &&
                  g_fault.deinit_calls == deinit_before,
              "KextSession: shutdown defers ac_drm_device_deinitialize while session is in flight");
        uint32_t in_word = 1u, out_word = 0u;
        size_t out_sz = sizeof(out_word);
        std::string kerr;
        (void)NativeComputeRunner::call_kext_struct_detached(
            session, 60u, &in_word, sizeof(in_word), &out_word, &out_sz, kerr);
        check(g_fault.live_devs == 1 && g_fault.deinit_calls == deinit_before,
              "KextSession: detached call after shutdown touches live ac_drm_device with 0 UAF");
        session.reset();
        check(g_fault.live_devs == 0 && g_fault.deinit_calls == deinit_before + 1 &&
                  g_fault.all_balanced(),
              "KextSession: dropping last session frees ac_drm_device cleanly with 0 leaks");
    }

    /* 26. PureVramRecyclePool: 15 s idle reap, >2 s survival, and unlocked free_bo destruction. */
    {
        using namespace gm::native;
        static_assert(kRecycleIdleReapNs == 15ull * 1000ull * 1000ull * 1000ull,
                      "default recycle idle reap must be 15 s");
        struct PoolMock {
            PureVramRecyclePool *pool = nullptr;
            uint64_t next_va = 0x10000000ull;
            uint32_t frees = 0u;
            uint32_t reentrant_acquires = 0u;
            bool in_reentrant = false;
            bool ok = true;
            static bool alloc_fn(void *c, uint64_t sz, uint64_t, MemDomain dom,
                                 uint64_t vm, bool map, NativeBo *out, std::string *) {
                auto *m = static_cast<PoolMock *>(c);
                *out = {};
                out->gpu_va = m->next_va;
                m->next_va += sz + 4096ull;
                out->size = sz;
                out->domain = dom;
                out->vm_flags = vm;
                out->cpu_mapped = map;
                out->zeroed = true;
                return true;
            }
            static void free_fn(void *c, NativeBo *bo) {
                auto *m = static_cast<PoolMock *>(c);
                ++m->frees;
                if (m->pool && !m->in_reentrant) {
                    m->in_reentrant = true;
                    (void)m->pool->stats();
                    NativeBo probe{};
                    bool pr = false;
                    std::string perr;
                    if (m->pool->acquire(4096ull, kPageBytes, MemDomain::Vram,
                                         kVmFlagReadable | kVmFlagWriteable | kVmFlagMtypeNc,
                                         false, 9u, false, probe, &pr, perr)) {
                        ++m->reentrant_acquires;
                    } else {
                        m->ok = false;
                    }
                    m->in_reentrant = false;
                }
                *bo = {};
            }
        };
        const uint64_t vm = kVmFlagReadable | kVmFlagWriteable | kVmFlagMtypeNc;
        PoolMock m_def{};
        NativeMemBackendOps ops_def{};
        ops_def.ctx = &m_def;
        ops_def.alloc_bo = PoolMock::alloc_fn;
        ops_def.free_bo = PoolMock::free_fn;
        PureVramRecyclePool long_pool(ops_def, 1ull << 20, 1ull << 20);
        NativeBo b0{}, b1{};
        bool reused = false;
        std::string perr;
        check(long_pool.acquire(65536ull, kPageBytes, MemDomain::Vram, vm, false, 1u, false, b0, &reused, perr),
              "RecyclePoolIdle: default 15s pool acquire");
        const uint64_t va0 = b0.gpu_va;
        long_pool.recycle(b0);
        std::this_thread::sleep_for(std::chrono::milliseconds(2100));
        check(long_pool.acquire(65536ull, kPageBytes, MemDomain::Vram, vm, false, 1u, false, b1, &reused, perr) &&
                  reused && b1.gpu_va == va0 && long_pool.stats().idle_evictions == 0u,
              "RecyclePoolIdle: entry survives >2 s under 15 s idle reap");
        long_pool.recycle(b1);

        PoolMock m_ul{};
        NativeMemBackendOps ops_ul{};
        ops_ul.ctx = &m_ul;
        ops_ul.alloc_bo = PoolMock::alloc_fn;
        ops_ul.free_bo = PoolMock::free_fn;
        PureVramRecyclePool ul_pool(ops_ul, 65536ull, 65536ull, 50ull * 1000ull * 1000ull);
        m_ul.pool = &ul_pool;
        NativeBo c0{}, c1{}, c2{};
        check(ul_pool.acquire(65536ull, kPageBytes, MemDomain::Vram, vm, false, 1u, false, c0, &reused, perr) &&
                  ul_pool.acquire(65536ull, kPageBytes, MemDomain::Vram, vm, false, 1u, false, c1, &reused, perr),
              "RecyclePoolUnlocked: cap-eviction setup");
        ul_pool.recycle(c0);
        ul_pool.recycle(c1);
        check(ul_pool.stats().cap_evictions == 1u && m_ul.frees >= 1u &&
                  m_ul.reentrant_acquires >= 1u && m_ul.ok,
              "RecyclePoolUnlocked: evict_oldest_locked destroys BO with mu_ unlocked");
        std::this_thread::sleep_for(std::chrono::milliseconds(70));
        check(ul_pool.acquire(65536ull, kPageBytes, MemDomain::Vram, vm, false, 1u, false, c2, &reused, perr) &&
                  !reused && ul_pool.stats().idle_evictions >= 1u && m_ul.ok,
              "RecyclePoolUnlocked: idle reap past threshold destroys BO with mu_ unlocked");
        ul_pool.recycle(c2);
        const uint32_t before_flush = m_ul.frees;
        ul_pool.flush_all();
        check(m_ul.frees > before_flush && m_ul.ok,
              "RecyclePoolUnlocked: flush_all destroys BO with mu_ unlocked");
        m_ul.pool = nullptr;
    }

    std::printf("\n=== Native Runner Shutdown Summary: %d PASS, %d FAIL ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
