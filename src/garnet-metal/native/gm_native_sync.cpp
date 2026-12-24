/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_sync.cpp - Pure-native 64-bit timeline synchronization with
 * lock-free 'GRTL' RO timeline page reads (0x80000004), monotonic
 * satisfied-value caching, ring allocators, and macOS ac_darwin backend.
 */
#include "gm_native_ws_policy.h"
#include "gm_native_sync.h"

#if __has_include("garnet_mesa_abi_flags.h")
#include "garnet_mesa_abi_flags.h"
#endif

#if defined(__APPLE__) && defined(HAVE_AMDGPU_DARWIN)
#include "amd/common/darwin/ac_darwin_kext.h"
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <mutex>
#include <unordered_map>
#endif

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace gm::native {

/* ---- NativeTimelineRoPage ---- */

NativeTimelineRoPage::~NativeTimelineRoPage() {
    detach();
}

bool NativeTimelineRoPage::attach(const NativeTimelineBackendOps &ops) {
    detach();
    if (!ops.map_ro_page) {
        return false;
    }
    /* Zero-trust guard: only allow the read-only 'GRTL' timeline handle (never BAR2 Page 0). */
    if (kMemTimelineRoPage == kMemBar2DoorbellDeny) {
        return false;
    }
    void *addr = nullptr;
    size_t sz = 0u;
    const int r = ops.map_ro_page(ops.ctx, kMemTimelineRoPage, &addr, &sz);
    if (r != 0 || !addr || sz != sizeof(rdna4n_timeline_ro_page)) {
        if (addr && ops.unmap_ro_page) {
            (void)ops.unmap_ro_page(ops.ctx, kMemTimelineRoPage, addr);
        }
        return false;
    }

    const auto *pg = static_cast<const rdna4n_timeline_ro_page *>(addr);
    const uint32_t magic = __atomic_load_n(&pg->magic, __ATOMIC_ACQUIRE);
    const uint32_t version = __atomic_load_n(&pg->version, __ATOMIC_ACQUIRE);
    const uint32_t sc = __atomic_load_n(&pg->slot_count, __ATOMIC_ACQUIRE);
    if (magic != RDNA4N_TIMELINE_RO_MAGIC || version != RDNA4N_TIMELINE_RO_VERSION ||
        sc == 0u || sc > RDNA4N_TIMELINE_RO_MAX_SLOTS) {
        if (ops.unmap_ro_page) {
            (void)ops.unmap_ro_page(ops.ctx, kMemTimelineRoPage, addr);
        }
        return false;
    }

    slot_count_.store(sc, std::memory_order_release);
    owned_mapping_ = true;
    unmap_fn_ = ops.unmap_ro_page;
    unmap_ctx_ = ops.ctx;
    page_.store(pg, std::memory_order_release);
    return true;
}

bool NativeTimelineRoPage::attach_raw(const void *page_ptr, size_t page_size) {
    detach();
    if (!page_ptr || page_size != sizeof(rdna4n_timeline_ro_page)) {
        return false;
    }
    const auto *pg = static_cast<const rdna4n_timeline_ro_page *>(page_ptr);
    const uint32_t magic = __atomic_load_n(&pg->magic, __ATOMIC_ACQUIRE);
    const uint32_t version = __atomic_load_n(&pg->version, __ATOMIC_ACQUIRE);
    const uint32_t sc = __atomic_load_n(&pg->slot_count, __ATOMIC_ACQUIRE);
    if (magic != RDNA4N_TIMELINE_RO_MAGIC || version != RDNA4N_TIMELINE_RO_VERSION ||
        sc == 0u || sc > RDNA4N_TIMELINE_RO_MAX_SLOTS) {
        return false;
    }
    slot_count_.store(sc, std::memory_order_release);
    owned_mapping_ = false;
    unmap_fn_ = nullptr;
    unmap_ctx_ = nullptr;
    page_.store(pg, std::memory_order_release);
    return true;
}

void NativeTimelineRoPage::detach() {
    const rdna4n_timeline_ro_page *pg = page_.exchange(nullptr, std::memory_order_acq_rel);
    slot_count_.store(0u, std::memory_order_release);
    if (pg && owned_mapping_ && unmap_fn_) {
        (void)unmap_fn_(unmap_ctx_, kMemTimelineRoPage, const_cast<rdna4n_timeline_ro_page *>(pg));
    }
    owned_mapping_ = false;
    unmap_fn_ = nullptr;
    unmap_ctx_ = nullptr;
}

bool NativeTimelineRoPage::try_read(uint32_t handle, uint64_t &out_value) const {
    const rdna4n_timeline_ro_page *pg = page_.load(std::memory_order_acquire);
    const uint32_t sc = slot_count_.load(std::memory_order_acquire);
    if (!pg || handle == 0u || handle > sc) {
        return false;
    }
    const rdna4n_timeline_ro_slot *slot = &pg->slots[handle - 1u];
    const uint64_t g1 = __atomic_load_n(&slot->handle_gen, __ATOMIC_ACQUIRE);
    if (g1 == 0ull || static_cast<uint32_t>(g1) != handle) {
        return false;
    }
    const uint64_t v = __atomic_load_n(&slot->value, __ATOMIC_ACQUIRE);
    const uint64_t g2 = __atomic_load_n(&slot->handle_gen, __ATOMIC_ACQUIRE);
    if (g1 != g2) {
        return false;
    }
    out_value = v;
    return true;
}

uint64_t NativeTimelineRoPage::completed_seq(uint32_t handle) const {
    uint64_t v = 0ull;
    return try_read(handle, v) ? v : 0ull;
}

#if defined(__APPLE__) && defined(HAVE_AMDGPU_DARWIN)
namespace {

int darwin_tl_create(void *ctx, uint64_t initial_value, uint32_t flags, uint32_t *out_handle) {
    return acd_kext_timeline_create(static_cast<struct acd_kext *>(ctx), initial_value, flags, out_handle);
}

int darwin_tl_destroy(void *ctx, uint32_t handle) {
    return acd_kext_timeline_destroy(static_cast<struct acd_kext *>(ctx), handle);
}

int darwin_tl_query(void *ctx, uint32_t handle, uint64_t *out_value, uint64_t *out_flags) {
    return acd_kext_timeline_query(static_cast<struct acd_kext *>(ctx), handle, out_value, out_flags);
}

int darwin_tl_signal(void *ctx, uint32_t handle, uint64_t value, uint64_t *out_new_value) {
    return acd_kext_timeline_signal(static_cast<struct acd_kext *>(ctx), handle, value, out_new_value);
}

int darwin_tl_wait(void *ctx,
                   uint32_t handle,
                   uint64_t target_value,
                   uint64_t rel_timeout_ns,
                   bool *out_satisfied,
                   uint64_t *out_current_value) {
    return acd_kext_timeline_wait(static_cast<struct acd_kext *>(ctx),
                                  handle, target_value, rel_timeout_ns,
                                  out_satisfied, out_current_value);
}

int darwin_tl_export(void *ctx, uint32_t handle, uint64_t *out_token) {
    if (!ctx || !out_token || handle == 0u)
        return -EINVAL;
    uint64_t sin[1] = {static_cast<uint64_t>(handle)};
    uint64_t sout[2] = {0ull, 0ull};
    uint32_t nsout = 2u;
    int r = acd_kext_call(static_cast<struct acd_kext *>(ctx),
                          ACD_SEL_TIMELINE_EXPORT, sin, 1u, nullptr, 0u,
                          sout, &nsout, nullptr, nullptr);
    if (r == 0)
        *out_token = sout[0];
    return r;
}

int darwin_tl_import(void *ctx, uint64_t token, uint32_t *out_handle, uint64_t *out_value) {
    return acd_kext_timeline_import(static_cast<struct acd_kext *>(ctx), token, out_handle, out_value);
}

int darwin_tl_submit(void *ctx,
                     uint32_t ctx_id,
                     const NativeSubmitIb *ibs,
                     uint32_t num_ibs,
                     const NativeTimelineDep *waits,
                     uint32_t num_waits,
                     const NativeTimelineDep *signals,
                     uint32_t num_signals,
                     uint64_t timeout_ns,
                     NativeTimelineSubmitOut *out) {
    if (!ctx || !ibs || num_ibs == 0u || num_ibs > RDNA4N_MAX_IBS || !out)
        return -EINVAL;
    if (num_waits > RDNA4N_TIMELINE_MAX_DEPS || num_signals > RDNA4N_TIMELINE_MAX_DEPS)
        return -EINVAL;

    struct rdna4n_cs_ib wire_ibs[RDNA4N_MAX_IBS] = {};
    for (uint32_t i = 0u; i < num_ibs; ++i) {
        wire_ibs[i].va_start = ibs[i].va_start;
        wire_ibs[i].ib_bytes = ibs[i].ib_bytes;
        wire_ibs[i].ip_type = ibs[i].ip_type;
        wire_ibs[i].flags = ibs[i].flags;
    }

    struct rdna4n_timeline_dep wire_waits[RDNA4N_TIMELINE_MAX_DEPS] = {};
    for (uint32_t i = 0u; i < num_waits; ++i) {
        wire_waits[i].handle = waits[i].handle;
        wire_waits[i].flags = waits[i].flags;
        wire_waits[i].value = waits[i].value;
    }

    struct rdna4n_timeline_dep wire_signals[RDNA4N_TIMELINE_MAX_DEPS] = {};
    for (uint32_t i = 0u; i < num_signals; ++i) {
        wire_signals[i].handle = signals[i].handle;
        wire_signals[i].flags = signals[i].flags;
        wire_signals[i].value = signals[i].value;
    }

    struct rdna4n_cs_timeline_out wire_out = {};
    int r = acd_kext_submit_timeline(static_cast<struct acd_kext *>(ctx),
                                     ctx_id, wire_ibs, num_ibs,
                                     false, 0u, 0u,
                                     num_waits ? wire_waits : nullptr, num_waits,
                                     num_signals ? wire_signals : nullptr, num_signals,
                                     timeout_ns, &wire_out);
    if (r == 0) {
        out->seqno = wire_out.seqno;
        out->flags = wire_out.flags;
        out->deferred_id = wire_out.deferred_id;
    }
    return r;
}

struct DarwinRoPageMapping {
    void *addr = nullptr;
    size_t size = 0u;
    uint32_t refs = 0u;
};

std::mutex g_darwin_ro_page_mu;
std::unordered_map<uint64_t, DarwinRoPageMapping> g_darwin_ro_page_map;

inline uint64_t darwin_ro_page_key(uint32_t raw_conn, uint32_t mem_handle) {
    return (static_cast<uint64_t>(raw_conn) << 32) | static_cast<uint64_t>(mem_handle);
}

int darwin_tl_map_ro_page(void *ctx, uint32_t mem_handle, void **out_addr, size_t *out_size) {
    if (!ctx || !out_addr || !out_size || mem_handle != kMemTimelineRoPage) {
        return -EINVAL;
    }
    uint32_t raw_conn = 0u;
    int r = acd_kext_get_conn(static_cast<struct acd_kext *>(ctx), &raw_conn);
    if (r != 0 || raw_conn == 0u) {
        return r ? r : -ENODEV;
    }
    const uint64_t key = darwin_ro_page_key(raw_conn, mem_handle);
    std::lock_guard<std::mutex> lock(g_darwin_ro_page_mu);
    auto it = g_darwin_ro_page_map.find(key);
    if (it != g_darwin_ro_page_map.end() && it->second.refs > 0u && it->second.addr != nullptr) {
        it->second.refs++;
        *out_addr = it->second.addr;
        *out_size = it->second.size;
        return 0;
    }
    mach_vm_address_t addr = 0;
    mach_vm_size_t sz = 0;
    kern_return_t kr = IOConnectMapMemory64(static_cast<io_connect_t>(raw_conn),
                                            mem_handle,
                                            mach_task_self(),
                                            &addr,
                                            &sz,
                                            kIOMapAnywhere | kIOMapReadOnly);
    if (kr != kIOReturnSuccess) {
        return acd_kr_to_errno(mem_handle, kr);
    }
    void *ptr = reinterpret_cast<void *>(static_cast<uintptr_t>(addr));
    g_darwin_ro_page_map[key] = DarwinRoPageMapping{ptr, static_cast<size_t>(sz), 1u};
    *out_addr = ptr;
    *out_size = static_cast<size_t>(sz);
    return 0;
}

int darwin_tl_unmap_ro_page(void *ctx, uint32_t mem_handle, void *addr) {
    if (!ctx || !addr || mem_handle != kMemTimelineRoPage) {
        return -EINVAL;
    }
    uint32_t raw_conn = 0u;
    int r = acd_kext_get_conn(static_cast<struct acd_kext *>(ctx), &raw_conn);
    if (r != 0 || raw_conn == 0u) {
        return r ? r : -ENODEV;
    }
    const uint64_t key = darwin_ro_page_key(raw_conn, mem_handle);
    std::lock_guard<std::mutex> lock(g_darwin_ro_page_mu);
    auto it = g_darwin_ro_page_map.find(key);
    if (it != g_darwin_ro_page_map.end() && it->second.addr == addr && it->second.refs > 0u) {
        it->second.refs--;
        if (it->second.refs > 0u) {
            return 0;
        }
        g_darwin_ro_page_map.erase(it);
    }
    kern_return_t kr = IOConnectUnmapMemory64(static_cast<io_connect_t>(raw_conn),
                                              mem_handle,
                                              mach_task_self(),
                                              static_cast<mach_vm_address_t>(reinterpret_cast<uintptr_t>(addr)));
    return (kr == kIOReturnSuccess) ? 0 : acd_kr_to_errno(mem_handle, kr);
}

} // namespace

NativeTimelineBackendOps make_darwin_timeline_backend(void *acd_kext_ptr) {
    NativeTimelineBackendOps ops;
    ops.create = darwin_tl_create;
    ops.destroy = darwin_tl_destroy;
    ops.query = darwin_tl_query;
    ops.signal = darwin_tl_signal;
    ops.wait = darwin_tl_wait;
    ops.export_token = darwin_tl_export;
    ops.import_token = darwin_tl_import;
    ops.submit_timeline = darwin_tl_submit;
    ops.map_ro_page = darwin_tl_map_ro_page;
    ops.unmap_ro_page = darwin_tl_unmap_ro_page;
    ops.ctx = acd_kext_ptr;
    return ops;
}
#endif /* __APPLE__ && HAVE_AMDGPU_DARWIN */

/* ---- NativeTimelineEvent ---- */

NativeTimelineEvent::~NativeTimelineEvent() {
    destroy();
}

void NativeTimelineEvent::note_observed(uint64_t observed_value) {
    uint64_t cur = cached_observed_.load(std::memory_order_acquire);
    while (observed_value > cur) {
        if (cached_observed_.compare_exchange_weak(
                cur, observed_value, std::memory_order_acq_rel, std::memory_order_acquire)) {
            break;
        }
    }
}

bool NativeTimelineEvent::create(NativeTimelineBackendOps ops,
                                 uint64_t initial_value,
                                 bool shared,
                                 std::string &out_error) {
    destroy();
    if (!ops.create || !ops.destroy || !ops.query || !ops.signal || !ops.wait) {
        out_error = "incomplete NativeTimelineBackendOps";
        return false;
    }
    uint32_t h = 0u;
    const uint32_t flags = shared ? kTimelineCreateSharedFlag : 0u;
    const int r = ops.create(ops.ctx, initial_value, flags, &h);
    if (r != 0 || h == 0u) {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "timeline create failed: %d", r);
        out_error = msg;
        return false;
    }

    ops_ = ops;
    handle_ = h;
    shared_ = shared;
    valid_ = true;
    poisoned_.store(false, std::memory_order_release);
    cached_observed_.store(initial_value, std::memory_order_release);
    query_traps_.store(0u, std::memory_order_relaxed);
    wait_traps_.store(0u, std::memory_order_relaxed);
    signal_traps_.store(0u, std::memory_order_relaxed);
    fast_path_hits_.store(0u, std::memory_order_relaxed);
    return true;
}

bool NativeTimelineEvent::import_shared(NativeTimelineBackendOps ops,
                                        uint64_t export_token,
                                        std::string &out_error) {
    destroy();
    if (!ops.import_token || !ops.destroy || !ops.query || !ops.signal || !ops.wait ||
        export_token == 0ull) {
        out_error = "invalid import_shared arguments or backend ops";
        return false;
    }
    uint32_t h = 0u;
    uint64_t cur_val = 0ull;
    const int r = ops.import_token(ops.ctx, export_token, &h, &cur_val);
    if (r != 0 || h == 0u) {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "timeline import failed: %d", r);
        out_error = msg;
        return false;
    }

    ops_ = ops;
    handle_ = h;
    shared_ = true;
    valid_ = true;
    poisoned_.store(false, std::memory_order_release);
    cached_observed_.store(cur_val, std::memory_order_release);
    query_traps_.store(0u, std::memory_order_relaxed);
    wait_traps_.store(0u, std::memory_order_relaxed);
    signal_traps_.store(0u, std::memory_order_relaxed);
    fast_path_hits_.store(0u, std::memory_order_relaxed);
    ro_page_hits_.store(0u, std::memory_order_relaxed);
    return true;
}

void NativeTimelineEvent::destroy() {
    if (valid_ && handle_ != 0u && ops_.destroy) {
        ops_.destroy(ops_.ctx, handle_);
    }
    valid_ = false;
    shared_ = false;
    handle_ = 0u;
    poisoned_.store(false, std::memory_order_release);
    cached_observed_.store(0ull, std::memory_order_release);
    ro_page_.store(nullptr, std::memory_order_release);
}

uint64_t NativeTimelineEvent::completed_seq() const {
    uint64_t cur = cached_observed_.load(std::memory_order_acquire);
    if (!valid_) {
        return cur;
    }
    const NativeTimelineRoPage *ro = ro_page_.load(std::memory_order_acquire);
    if (ro) {
        uint64_t ro_val = 0ull;
        if (ro->try_read(handle_, ro_val)) {
            ro_page_hits_.fetch_add(1u, std::memory_order_relaxed);
            while (ro_val > cur) {
                if (cached_observed_.compare_exchange_weak(
                        cur, ro_val, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    cur = ro_val;
                    break;
                }
            }
        }
    }
    return cur;
}

bool NativeTimelineEvent::is_satisfied(uint64_t target_value) {
    if (!valid_)
        return false;
    if (cached_observed_.load(std::memory_order_acquire) >= target_value) {
        fast_path_hits_.fetch_add(1u, std::memory_order_relaxed);
        return true;
    }
    if (completed_seq() >= target_value) {
        fast_path_hits_.fetch_add(1u, std::memory_order_relaxed);
        return true;
    }
    uint64_t live = 0ull;
    uint64_t flags = 0ull;
    if (!query_live(live, &flags))
        return false;
    return live >= target_value;
}

bool NativeTimelineEvent::query_live(uint64_t &out_value, uint64_t *out_flags) {
    out_value = 0ull;
    if (out_flags)
        *out_flags = 0ull;
    if (!valid_ || !ops_.query)
        return false;

    query_traps_.fetch_add(1u, std::memory_order_relaxed);
    uint64_t v = 0ull;
    uint64_t flags = 0ull;
    const int r = ops_.query(ops_.ctx, handle_, &v, &flags);
    if (r != 0) {
        if (r == -ECANCELED || r == -EIO)
            poisoned_.store(true, std::memory_order_release);
        return false;
    }
    if (flags & kTimelineStatePoisoned)
        poisoned_.store(true, std::memory_order_release);
    note_observed(v);
    out_value = cached_observed_.load(std::memory_order_acquire);
    if (out_flags)
        *out_flags = flags;
    return true;
}

bool NativeTimelineEvent::signal_cpu(uint64_t value, std::string &out_error) {
    if (!valid_ || !ops_.signal) {
        out_error = "timeline event is not initialized";
        return false;
    }
    if (poisoned_.load(std::memory_order_acquire)) {
        out_error = "timeline event is poisoned";
        return false;
    }
    const uint64_t cur = cached_observed_.load(std::memory_order_acquire);
    if (value < cur) {
        out_error = "timeline signal value must be monotonic (>= observed value)";
        return false;
    }
    signal_traps_.fetch_add(1u, std::memory_order_relaxed);
    uint64_t new_val = value;
    const int r = ops_.signal(ops_.ctx, handle_, value, &new_val);
    if (r != 0) {
        if (r == -ECANCELED || r == -EIO)
            poisoned_.store(true, std::memory_order_release);
        char msg[128];
        std::snprintf(msg, sizeof(msg), "timeline signal failed: %d", r);
        out_error = msg;
        return false;
    }
    note_observed(new_val >= value ? new_val : value);
    return true;
}

TimelineWaitStatus NativeTimelineEvent::wait(uint64_t target_value,
                                             uint64_t timeout_ns,
                                             uint64_t *out_observed) {
    if (!valid_ || !ops_.wait) {
        if (out_observed)
            *out_observed = 0ull;
        return TimelineWaitStatus::Invalid;
    }

    const uint64_t cached = cached_observed_.load(std::memory_order_acquire);
    if (cached >= target_value) {
        fast_path_hits_.fetch_add(1u, std::memory_order_relaxed);
        if (out_observed)
            *out_observed = cached;
        return TimelineWaitStatus::Satisfied;
    }
    const uint64_t ro_seq = completed_seq();
    if (ro_seq >= target_value) {
        fast_path_hits_.fetch_add(1u, std::memory_order_relaxed);
        if (out_observed)
            *out_observed = ro_seq;
        return TimelineWaitStatus::Satisfied;
    }

    if (poisoned_.load(std::memory_order_acquire)) {
        if (out_observed)
            *out_observed = cached;
        return TimelineWaitStatus::DeviceLost;
    }

    wait_traps_.fetch_add(1u, std::memory_order_relaxed);
    bool satisfied = false;
    uint64_t cur_val = cached;
    const int r = ops_.wait(ops_.ctx, handle_, target_value, timeout_ns, &satisfied, &cur_val);
    note_observed(cur_val);
    const uint64_t latest = cached_observed_.load(std::memory_order_acquire);
    if (out_observed)
        *out_observed = latest;

    if (r == 0) {
        if (satisfied || latest >= target_value) {
            note_observed(target_value);
            if (out_observed)
                *out_observed = cached_observed_.load(std::memory_order_acquire);
            return TimelineWaitStatus::Satisfied;
        }
        return TimelineWaitStatus::Timeout;
    }
    if (r == -ETIMEDOUT || r == -EAGAIN)
        return TimelineWaitStatus::Timeout;
    if (r == -ECANCELED || r == -ETIME || r == -EIO) {
        poisoned_.store(true, std::memory_order_release);
        return TimelineWaitStatus::DeviceLost;
    }
    return TimelineWaitStatus::Error;
}

bool NativeTimelineEvent::export_shared_token(uint64_t &out_token, std::string &out_error) {
    out_token = 0ull;
    if (!valid_ || !shared_) {
        out_error = "only valid shared timeline events can be exported";
        return false;
    }
    if (!ops_.export_token) {
        out_error = "backend does not support timeline export";
        return false;
    }
    uint64_t tok = 0ull;
    const int r = ops_.export_token(ops_.ctx, handle_, &tok);
    if (r != 0 || tok == 0ull) {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "timeline export failed: %d", r);
        out_error = msg;
        return false;
    }
    out_token = tok;
    return true;
}

NativeTimelineDep NativeTimelineEvent::make_dep(uint64_t value, uint32_t flags) const {
    return NativeTimelineDep{handle_, flags, value};
}

NativeTimelineStats NativeTimelineEvent::stats() const {
    NativeTimelineStats s;
    s.query_traps = query_traps_.load(std::memory_order_relaxed);
    s.wait_traps = wait_traps_.load(std::memory_order_relaxed);
    s.signal_traps = signal_traps_.load(std::memory_order_relaxed);
    s.fast_path_hits = fast_path_hits_.load(std::memory_order_relaxed);
    s.ro_page_hits = ro_page_hits_.load(std::memory_order_relaxed);
    return s;
}

/* ---- NativeStagingRing ---- */

void NativeStagingRing::reset(uint64_t capacity_bytes, uint64_t alignment) {
    capacity_ = capacity_bytes;
    align_ = (alignment > 1u && (alignment & (alignment - 1u)) == 0u) ? alignment : 256ull;
    head_ = 0ull;
    tail_ = 0ull;
    used_ = 0ull;
    next_ticket_ = 1ull;
    ring_head_ = 0u;
    ring_count_ = 0u;
    if (capacity_bytes > 0ull && ring_.size() < 64u) {
        ring_.resize(64u);
    }
}

void NativeStagingRing::ensure_ring_space() {
    if (ring_count_ < ring_.size()) {
        return;
    }
    const size_t new_cap = ring_.empty() ? 64u : ring_.size() * 2u;
    std::vector<Entry> next(new_cap);
    for (size_t i = 0u; i < ring_count_; ++i) {
        next[i] = ring_[(ring_head_ + i) % ring_.size()];
    }
    ring_.swap(next);
    ring_head_ = 0u;
}

NativeStagingRing::Entry *NativeStagingRing::find_ticket_o1(uint64_t ticket_id) {
    if (ticket_id == 0ull || ring_count_ == 0u || ring_.empty()) {
        return nullptr;
    }
    const uint64_t head_tid = ring_[ring_head_].ticket_id;
    if (ticket_id < head_tid) {
        return nullptr;
    }
    const uint64_t dist = ticket_id - head_tid;
    if (dist >= ring_count_) {
        return nullptr;
    }
    Entry &e = ring_[(ring_head_ + static_cast<size_t>(dist)) % ring_.size()];
    return (e.ticket_id == ticket_id) ? &e : nullptr;
}

uint32_t NativeStagingRing::reclaim(uint64_t completed_seq) {
    uint32_t reclaimed = 0u;
    while (ring_count_ > 0u) {
        const Entry &e = ring_[ring_head_];
        const bool retired = e.cancelled || (e.retire_seq > 0ull && completed_seq >= e.retire_seq);
        if (!retired) {
            break;
        }
        const uint64_t total = e.size + e.pad;
        used_ = (total <= used_) ? (used_ - total) : 0ull;
        tail_ = capacity_ ? ((e.offset + e.size) % capacity_) : 0ull;
        ring_head_ = (ring_head_ + 1u) % ring_.size();
        --ring_count_;
        ++reclaimed;
    }
    if (ring_count_ == 0u) {
        head_ = 0ull;
        tail_ = 0ull;
        used_ = 0ull;
    }
    return reclaimed;
}

bool NativeStagingRing::try_alloc(uint64_t size_bytes, uint64_t completed_seq, Slice &out_slice) {
    out_slice = {};
    if (capacity_ == 0ull || size_bytes == 0ull) {
        return false;
    }
    (void)reclaim(completed_seq);

    const uint64_t mask = align_ - 1ull;
    if (size_bytes > UINT64_MAX - mask) {
        return false;
    }
    const uint64_t aligned_sz = (size_bytes + mask) & ~mask;
    if (aligned_sz > capacity_) {
        return false;
    }

    uint64_t offset = (head_ + mask) & ~mask;
    uint64_t pad = offset - head_;
    if (offset + aligned_sz > capacity_) {
        /* Wrap cleanly to offset 0; charge trailing unused tail bytes as pad. */
        pad = capacity_ - head_;
        offset = 0ull;
    }

    const uint64_t need = aligned_sz + pad;
    if (used_ + need > capacity_) {
        return false;
    }
    if (ring_count_ > 0u && offset == 0ull && pad == (capacity_ - head_)) {
        const Entry &oldest = ring_[ring_head_];
        if (aligned_sz > oldest.offset) {
            return false;
        }
    }

    ensure_ring_space();
    const uint64_t tid = next_ticket_++;
    Entry e{};
    e.offset = offset;
    e.size = aligned_sz;
    e.pad = pad;
    e.ticket_id = tid;
    e.retire_seq = 0ull;
    e.cancelled = false;
    const size_t tail_idx = (ring_head_ + ring_count_) % ring_.size();
    ring_[tail_idx] = e;
    ++ring_count_;

    head_ = (offset + aligned_sz) % capacity_;
    used_ += need;

    out_slice.offset = offset;
    out_slice.size = aligned_sz;
    out_slice.ticket_id = tid;
    return true;
}

void NativeStagingRing::mark_submitted(uint64_t ticket_id, uint64_t retire_seq) {
    if (ticket_id == 0ull || retire_seq == 0ull) {
        return;
    }
    if (Entry *e = find_ticket_o1(ticket_id)) {
        e->retire_seq = retire_seq;
    }
}

void NativeStagingRing::cancel_uncommitted(uint64_t ticket_id) {
    if (ticket_id == 0ull) {
        return;
    }
    if (Entry *e = find_ticket_o1(ticket_id)) {
        if (e->retire_seq == 0ull) {
            e->cancelled = true;
        }
    }
}

/* ---- StagingGenTracker ---- */

void StagingGenTracker::reset() {
    next_gen_ = 1ull;
    head_gen_ = 1ull;
    retired_watermark_ = 0ull;
    head_idx_ = 0u;
    count_ = 0u;
    if (done_.size() < 64u) {
        done_.assign(64u, 0u);
    }
}

void StagingGenTracker::grow() {
    const size_t new_cap = done_.empty() ? 64u : done_.size() * 2u;
    std::vector<uint8_t> next(new_cap, 0u);
    for (size_t i = 0u; i < count_; ++i) {
        next[i] = done_[(head_idx_ + i) % done_.size()];
    }
    done_.swap(next);
    head_idx_ = 0u;
}

uint64_t StagingGenTracker::alloc_gen() {
    if (count_ == done_.size()) {
        grow();
    }
    const size_t tail_idx = (head_idx_ + count_) % done_.size();
    done_[tail_idx] = 0u;
    ++count_;
    return next_gen_++;
}

uint64_t StagingGenTracker::mark_retired(uint64_t gen) {
    if (gen == 0ull || gen < head_gen_ || (gen - head_gen_) >= count_) {
        return retired_watermark_;
    }
    const size_t idx = (head_idx_ + static_cast<size_t>(gen - head_gen_)) % done_.size();
    done_[idx] = 1u;
    while (count_ > 0u && done_[head_idx_] != 0u) {
        done_[head_idx_] = 0u;
        head_idx_ = (head_idx_ + 1u) % done_.size();
        --count_;
        ++head_gen_;
    }
    if (head_gen_ > 1ull && (head_gen_ - 1ull) > retired_watermark_) {
        retired_watermark_ = head_gen_ - 1ull;
    }
    return retired_watermark_;
}

/* ---- NativeChunkedStagingRing ---- */

void NativeChunkedStagingRing::reset(uint64_t alignment, uint32_t max_chunks) {
    align_ = (alignment > 1u && (alignment & (alignment - 1u)) == 0u) ? alignment : 256ull;
    max_chunks_ = max_chunks ? max_chunks : kDefaultMaxChunks;
    alloc_cursor_ = 0u;
    chunks_.clear();
}

uint32_t NativeChunkedStagingRing::add_chunk(uint64_t capacity_bytes) {
    if (capacity_bytes == 0ull || chunks_.size() >= max_chunks_) {
        return UINT32_MAX;
    }
    chunks_.emplace_back(capacity_bytes, align_);
    return static_cast<uint32_t>(chunks_.size() - 1u);
}

bool NativeChunkedStagingRing::try_alloc(uint64_t size_bytes,
                                         uint64_t completed_gen,
                                         ChunkSlice &out_slice) {
    out_slice = {};
    if (chunks_.empty() || size_bytes == 0ull) {
        return false;
    }
    const size_t n = chunks_.size();
    for (size_t step = 0u; step < n; ++step) {
        const size_t idx = (alloc_cursor_ + step) % n;
        NativeStagingRing::Slice s{};
        if (chunks_[idx].try_alloc(size_bytes, completed_gen, s)) {
            if ((s.ticket_id >> 48) != 0ull) {
                chunks_[idx].cancel_uncommitted(s.ticket_id);
                return false;
            }
            alloc_cursor_ = idx;
            out_slice.chunk_index = static_cast<uint32_t>(idx);
            out_slice.offset = s.offset;
            out_slice.size = s.size;
            out_slice.ticket_id = (static_cast<uint64_t>(idx) << 48) | s.ticket_id;
            return true;
        }
    }
    return false;
}

void NativeChunkedStagingRing::mark_submitted(uint64_t packed_ticket_id, uint64_t retire_seq) {
    if (packed_ticket_id == 0ull || retire_seq == 0ull) {
        return;
    }
    const uint32_t idx = static_cast<uint32_t>(packed_ticket_id >> 48);
    const uint64_t local_tid = packed_ticket_id & 0xFFFFFFFFFFFFull;
    if (idx < chunks_.size()) {
        chunks_[idx].mark_submitted(local_tid, retire_seq);
    }
}

void NativeChunkedStagingRing::cancel_uncommitted(uint64_t packed_ticket_id) {
    if (packed_ticket_id == 0ull) {
        return;
    }
    const uint32_t idx = static_cast<uint32_t>(packed_ticket_id >> 48);
    const uint64_t local_tid = packed_ticket_id & 0xFFFFFFFFFFFFull;
    if (idx < chunks_.size()) {
        chunks_[idx].cancel_uncommitted(local_tid);
    }
}

uint32_t NativeChunkedStagingRing::reclaim(uint64_t completed_gen) {
    uint32_t total = 0u;
    for (auto &c : chunks_) {
        total += c.reclaim(completed_gen);
    }
    return total;
}

uint64_t NativeChunkedStagingRing::total_capacity() const {
    uint64_t sum = 0ull;
    for (const auto &c : chunks_) {
        sum += c.capacity();
    }
    return sum;
}

uint64_t NativeChunkedStagingRing::total_used_bytes() const {
    uint64_t sum = 0ull;
    for (const auto &c : chunks_) {
        sum += c.used_bytes();
    }
    return sum;
}

/* ---- Timeline Submission Helper ---- */

ComputeWaitPlan plan_compute_kernel_waits(const std::vector<NativeTimelineSubmitWait> &pending_waits,
                                          bool engine_supports_timeline_waits,
                                          uint32_t max_gpu_waits) {
    ComputeWaitPlan plan;
    std::vector<NativeTimelineSubmitWait> unsatisfied;
    unsatisfied.reserve(pending_waits.size());
    for (const auto &w : pending_waits) {
        if (!w.event || !w.event->is_valid()) {
            plan.ok = false;
            plan.error = "compute timeline wait references invalid event";
            return plan;
        }
        if (w.event->is_poisoned()) {
            plan.ok = false;
            plan.error = "compute timeline wait references poisoned event";
            return plan;
        }
        if (w.event->completed_seq() >= w.value) {
            ++plan.elided_ro_waits;
            continue;
        }
        unsatisfied.push_back(w);
    }

    if (!engine_supports_timeline_waits || max_gpu_waits == 0u) {
        plan.cpu_fallback_waits = std::move(unsatisfied);
        plan.needs_cpu_flush = !plan.cpu_fallback_waits.empty();
        return plan;
    }

    if (unsatisfied.size() <= max_gpu_waits) {
        plan.gpu_submit_waits = std::move(unsatisfied);
        plan.needs_cpu_flush = false;
        return plan;
    }

    const size_t spill = unsatisfied.size() - static_cast<size_t>(max_gpu_waits);
    plan.cpu_fallback_waits.assign(unsatisfied.begin(), unsatisfied.begin() + static_cast<std::ptrdiff_t>(spill));
    plan.gpu_submit_waits.assign(unsatisfied.begin() + static_cast<std::ptrdiff_t>(spill), unsatisfied.end());
    plan.needs_cpu_flush = !plan.cpu_fallback_waits.empty();
    return plan;
}

bool prepare_timeline_deps(const std::vector<NativeTimelineSubmitWait> &waits,
                           const std::vector<NativeTimelineSubmitSignal> &signals,
                           std::vector<NativeTimelineDep> &out_waits,
                           std::vector<NativeTimelineDep> &out_signals,
                           uint32_t *out_elided_waits,
                           std::string &out_error) {
    out_waits.clear();
    out_signals.clear();
    if (out_elided_waits)
        *out_elided_waits = 0u;
    if (signals.size() > kTimelineMaxDeps) {
        out_error = "timeline signal dependency count exceeds kTimelineMaxDeps";
        return false;
    }

    out_waits.reserve(waits.size());
    uint32_t elided = 0u;
    for (const auto &w : waits) {
        if (!w.event || !w.event->is_valid()) {
            out_error = "submit wait references invalid timeline event";
            return false;
        }
        if (w.event->is_poisoned()) {
            out_error = "submit wait references poisoned timeline event";
            return false;
        }
        /* Monotonic fast-path: check cache + 'GRTL' RO timeline page with zero traps. */
        if (w.event->completed_seq() >= w.value) {
            ++elided;
            continue;
        }
        out_waits.push_back(w.event->make_dep(w.value, w.flags));
    }
    if (out_waits.size() > kTimelineMaxDeps) {
        out_error = "unsatisfied timeline wait dependency count exceeds kTimelineMaxDeps";
        return false;
    }

    out_signals.reserve(signals.size());
    for (const auto &s : signals) {
        if (!s.event || !s.event->is_valid()) {
            out_error = "submit signal references invalid timeline event";
            return false;
        }
        if (s.event->is_poisoned()) {
            out_error = "submit signal references poisoned timeline event";
            return false;
        }
        out_signals.push_back(s.event->make_dep(s.value, s.flags));
    }

    if (out_elided_waits)
        *out_elided_waits = elided;
    return true;
}

bool submit_with_timelines(const NativeTimelineBackendOps &ops,
                           uint32_t ctx_id,
                           const NativeSubmitIb *ibs,
                           uint32_t num_ibs,
                           const std::vector<NativeTimelineSubmitWait> &waits,
                           const std::vector<NativeTimelineSubmitSignal> &signals,
                           uint64_t timeout_ns,
                           NativeTimelineSubmitOut &out,
                           uint32_t *out_elided_waits,
                           std::string &out_error) {
    out = {};
    if (out_elided_waits)
        *out_elided_waits = 0u;
    if (!ops.submit_timeline || !ibs || num_ibs == 0u) {
        out_error = "invalid submit_with_timelines arguments";
        return false;
    }

    std::vector<NativeTimelineDep> wire_waits;
    std::vector<NativeTimelineDep> wire_signals;
    uint32_t elided = 0u;
    if (!prepare_timeline_deps(waits, signals, wire_waits, wire_signals, &elided, out_error)) {
        return false;
    }

    const int r = ops.submit_timeline(ops.ctx, ctx_id, ibs, num_ibs,
                                      wire_waits.empty() ? nullptr : wire_waits.data(),
                                      static_cast<uint32_t>(wire_waits.size()),
                                      wire_signals.empty() ? nullptr : wire_signals.data(),
                                      static_cast<uint32_t>(wire_signals.size()),
                                      timeout_ns, &out);
    if (r != 0) {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "submit_timeline failed: %d", r);
        out_error = msg;
        return false;
    }

    if (out_elided_waits)
        *out_elided_waits = elided;
    return true;
}

bool native_async_render_ready(bool is_windowserver, const char *env_override) {
    if (ws_refuses(is_windowserver, WsFeature::AsyncRender)) {
        return false;
    }
    const char *val = env_override ? env_override : std::getenv("GARNET_NATIVE_ASYNC_RENDER");
    return !(val != nullptr && val[0] == '0' && val[1] == '\0');
}

bool native_cb_can_fastpath_empty(bool has_batches,
                                  bool has_pending_drawables,
                                  bool has_post_retire_callbacks,
                                  bool has_unsatisfied_waits,
                                  bool has_queue_in_flight,
                                  bool has_handlers) {
    return !has_batches && !has_pending_drawables &&
           !has_post_retire_callbacks && !has_unsatisfied_waits &&
           !has_queue_in_flight && !has_handlers;
}

CrossEngineOrderPlan plan_cross_engine_order(PendingGpuEngine target,
                                             const QueueEngineState &state,
                                             const CrossEngineCaps &caps) {
    CrossEngineOrderPlan plan{};
    auto add_gpu_wait = [&](uint64_t tl_val) {
        if (tl_val > plan.gpu_timeline_wait_val) {
            plan.gpu_timeline_wait_val = tl_val;
        }
    };

    switch (target) {
    case PendingGpuEngine::Compute:
        if (caps.has_kernel_timeline_dag && caps.sdma_supports_timeline_dag &&
            caps.target_supports_timeline && state.last_sdma_tl_val != 0ull) {
            add_gpu_wait(state.last_sdma_tl_val);
        } else if (state.last_sdma_seq != 0ull) {
            plan.wait_sdma_cpu = true;
            plan.sdma_cpu_seq = state.last_sdma_seq;
        }

        if (caps.has_kernel_timeline_dag && caps.target_supports_timeline &&
            state.last_gfx_tl_val != 0ull && state.last_gfx_comp_seq == 0ull) {
            add_gpu_wait(state.last_gfx_tl_val);
        } else if (state.last_gfx_seq != 0ull || state.last_gfx_comp_seq != 0ull) {
            plan.wait_gfx_cpu = true;
            plan.gfx_cpu_seq = state.last_gfx_seq;
            plan.gfx_comp_cpu_seq = state.last_gfx_comp_seq;
        }

        plan.emit_gpu_timeline_signal =
            caps.has_kernel_timeline_dag && caps.target_supports_timeline;
        break;

    case PendingGpuEngine::Gfx:
        if (caps.has_kernel_timeline_dag && caps.sdma_supports_timeline_dag &&
            caps.target_supports_timeline && state.last_sdma_tl_val != 0ull) {
            add_gpu_wait(state.last_sdma_tl_val);
        } else if (state.last_sdma_seq != 0ull) {
            plan.wait_sdma_cpu = true;
            plan.sdma_cpu_seq = state.last_sdma_seq;
        }

        if (caps.has_kernel_timeline_dag && caps.target_supports_timeline &&
            state.last_compute_tl_val != 0ull) {
            add_gpu_wait(state.last_compute_tl_val);
        } else if (state.last_compute_seq != 0ull) {
            plan.wait_compute_cpu = true;
            plan.compute_cpu_seq = state.last_compute_seq;
        }

        plan.emit_gpu_timeline_signal =
            caps.has_kernel_timeline_dag && caps.target_supports_timeline;
        break;

    case PendingGpuEngine::Sdma:
        if (caps.has_kernel_timeline_dag && caps.sdma_supports_timeline_dag &&
            caps.target_supports_timeline && state.last_compute_tl_val != 0ull) {
            add_gpu_wait(state.last_compute_tl_val);
        } else if (state.last_compute_seq != 0ull) {
            plan.wait_compute_cpu = true;
            plan.compute_cpu_seq = state.last_compute_seq;
        }

        if (caps.has_kernel_timeline_dag && caps.sdma_supports_timeline_dag &&
            caps.target_supports_timeline && state.last_gfx_tl_val != 0ull &&
            state.last_gfx_comp_seq == 0ull) {
            add_gpu_wait(state.last_gfx_tl_val);
        } else if (state.last_gfx_seq != 0ull || state.last_gfx_comp_seq != 0ull) {
            plan.wait_gfx_cpu = true;
            plan.gfx_cpu_seq = state.last_gfx_seq;
            plan.gfx_comp_cpu_seq = state.last_gfx_comp_seq;
        }

        plan.emit_gpu_timeline_signal =
            caps.has_kernel_timeline_dag && caps.sdma_supports_timeline_dag &&
            caps.target_supports_timeline;
        break;
    }

    return plan;
}

} // namespace gm::native
