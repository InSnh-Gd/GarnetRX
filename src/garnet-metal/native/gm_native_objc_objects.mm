/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_objects.mm - Pure-native Objective-C++ Metal buffer, function,
 * library, and compute pipeline implementations over NativeComputeRunner
 * (MES 12.1 UMQ / SDMA 7.0) and NativeMetal-AMD (MTLB/Bitcode/AIR -> NIR -> ACO).
 *
 * Command queue/buffer live in gm_native_objc_command.mm; compute/blit encoders
 * live in gm_native_objc_encoders.mm.
 */
#import "gm_native_objc_log.h"
#import "gm_native_objc_objects_internal.h"
#import <objc/message.h>
#import "gm_native_objc_binary_archive.h"
#import "gm_native_objc_heap.h"
#import "gm_native_objc_ift.h"
#import "gm_native_objc_resource.h"
#import "gm_native_objc_texture.h"
#import "gm_native_objc_sparse.h"
#import "gm_native_objc_vft.h"

#include "nm_air_metadata.h"
#include "nm_air_mpp.h"
#include "nm_air_to_nir.h"
#include "nm_bitcode_reader.h"
#include "nm_mtlb_parser.h"
#include "gm_native_dynlib_pure.h"
#include "gm_native_icb.h"
#include "gm_native_rt_cm_pure.h"
#include "amd/common/ac_gpu_info.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <limits>
#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <os/log.h>
#endif
#include <string>
#include <sys/sysctl.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace gm::native::objc_detail {

NSInteger status_to_err_code(gm::native::mtl::MtlStatus st) {
    using gm::native::mtl::MtlStatus;
    switch (st) {
    case MtlStatus::Unsupported:
        return 1; /* GMNativeMetalErrorUnsupported */
    case MtlStatus::InvalidArgument:
    case MtlStatus::OutOfBounds:
    case MtlStatus::Overlap:
        return 5; /* GMNativeMetalErrorInvalidArgument */
    case MtlStatus::InvalidState:
    default:
        return 4; /* GMNativeMetalErrorDispatchFailed */
    }
}


NSError * _Nullable gmRunComputeIcbBlock(gm::native::mtl::GarnetDeviceCore &core,
                                         const ComputeIcbExecParams &p,
                                         uint64_t &out_seq) {
    using namespace gm::native;
    out_seq = 0ull;
    std::lock_guard<std::mutex> runLock(core.runnerMutex);
    if (!core.runner || !core.runner->is_initialized()) {
        return gm::native::mtl::make_native_objc_error(2, @"compute runner not initialized");
    }
    NativeComputeRunner &runner = *core.runner;
    const auto &prof = runner.gpu_profile();
    if (!core.icbExpandKernelReady) {
        std::string err;
        if (!runner.compile_meta_icb_expand(false, core.icbExpandKernel, err)) {
            return gm::native::mtl::make_native_objc_error(
                3, [NSString stringWithFormat:@"ICB expander compile failed: %s", err.c_str()]);
        }
        core.icbExpandKernelReady = true;
    }
    if (core.icbPsoTableBO.gpu_va == 0ull) {
        NativeBuffer bo{};
        std::string err;
        const uint64_t bytes =
            static_cast<uint64_t>(kNativeIcbMaxPsoCount) * sizeof(NativeIcbComputePsoMirror);
        if (!runner.alloc_buffer(bytes, false, bo, err) || !bo.cpu) {
            return gm::native::mtl::make_native_objc_error(4, @"ICB PSO mirror table alloc failed");
        }
        std::memset(bo.cpu, 0, static_cast<size_t>(bytes));
        core.icbPsoTableBO = bo;
    }

    const bool use_indirect = (p.flags & NATIVE_ICB_FLAG_USE_INDIRECT_RANGE) != 0u;
    const uint32_t output_slots = use_indirect ? p.max_commands : p.direct_length;
    if (output_slots == 0u) return nil;

    uint32_t cmds_per_ib = kNativeIcbDefaultMaxCmdsPerIb;
    while ((output_slots + cmds_per_ib - 1u) / cmds_per_ib > kNativeIcbMaxIbChunks) {
        cmds_per_ib *= 2u;
    }
    if (cmds_per_ib > output_slots) cmds_per_ib = output_slots;
    const uint32_t chunks = (output_slots + cmds_per_ib - 1u) / cmds_per_ib;
    const uint32_t chunk_cap_dw =
        cmds_per_ib * kNativeIcbComputeSlotPm4Dwords +
        (chunks > 1u ? kNativeIcbChainTailDwords : 0u);
    const uint64_t chunk_stride =
        (static_cast<uint64_t>(chunk_cap_dw) * 4ull + kNativeIcbIbChunkAlignBytes - 1ull) &
        ~(static_cast<uint64_t>(kNativeIcbIbChunkAlignBytes) - 1ull);
    const uint64_t need_ib_bytes = static_cast<uint64_t>(chunks) * chunk_stride;
    if (need_ib_bytes > kNativeIcbMaxTotalIbBytes) {
        return gm::native::mtl::make_native_objc_error(4, @"compute ICB expansion budget exceeded");
    }

    NativeBuffer out_ib_bo{}, stage_bo{}, params_bo{}, parent_bo{}, template_bo{};
    auto freeAll = [&]() {
        if (template_bo.gpu_va != 0ull) runner.free_buffer(template_bo);
        template_bo = {};
        if (parent_bo.gpu_va != 0ull) runner.free_buffer(parent_bo);
        if (params_bo.gpu_va != 0ull) runner.free_buffer(params_bo);
        if (stage_bo.gpu_va != 0ull) runner.free_buffer(stage_bo);
        if (out_ib_bo.gpu_va != 0ull) runner.free_buffer(out_ib_bo);
        parent_bo = {};
        params_bo = {};
        stage_bo = {};
        out_ib_bo = {};
    };
    auto deferAllUntil = [&](uint64_t seq) {
        if (template_bo.gpu_va != 0ull) runner.defer_free_buffer(template_bo, seq);
        template_bo = {};
        if (parent_bo.gpu_va != 0ull) runner.defer_free_buffer(parent_bo, seq);
        if (params_bo.gpu_va != 0ull) runner.defer_free_buffer(params_bo, seq);
        if (stage_bo.gpu_va != 0ull) runner.defer_free_buffer(stage_bo, seq);
        if (out_ib_bo.gpu_va != 0ull) runner.defer_free_buffer(out_ib_bo, seq);
        parent_bo = {};
        params_bo = {};
        stage_bo = {};
        out_ib_bo = {};
    };

    std::string err;
    if (!runner.alloc_exec_buffer(need_ib_bytes, false, out_ib_bo, err)) {
        freeAll();
        return gm::native::mtl::make_native_objc_error(
            4, [NSString stringWithFormat:@"ICB out IB alloc failed: %s", err.c_str()]);
    }
    /* A kernel that reads textures or samplers needs the whole table for every command. */
    const uint64_t stride = p.stage_templates.empty()
        ? kNativeIcbStageTableStrideBytes
        : (sizeof(gm::native::mtl::ComputeImageTable) + 63u) & ~uint64_t(63u);
    const uint64_t stage_bytes = static_cast<uint64_t>(output_slots) * stride;
    if (stage_bytes > kNativeIcbMaxStageTableBytes) {
        freeAll();
        return gm::native::mtl::make_native_objc_error(4, @"compute ICB stage table budget exceeded");
    }
    if (!runner.alloc_buffer(stage_bytes, false, stage_bo, err)) {
        freeAll();
        return gm::native::mtl::make_native_objc_error(
            4, [NSString stringWithFormat:@"ICB stage table alloc failed: %s", err.c_str()]);
    }
    if (stage_bo.cpu) {
        std::memset(stage_bo.cpu, 0, static_cast<size_t>(stage_bytes));
    }
    const uint32_t pso_count = std::max(1u, core.icbPsoCount);
    uint64_t template_table_va = 0ull;
    if (!p.stage_templates.empty()) {
        const uint64_t head = (uint64_t(pso_count) * 16u + 63u) & ~uint64_t(63u);
        if (!runner.alloc_buffer(head + p.stage_templates.size() * stride, false, template_bo, err) ||
            !template_bo.cpu) {
            freeAll();
            return gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"ICB stage template alloc failed: %s", err.c_str()]);
        }
        auto *bytes = static_cast<uint8_t *>(template_bo.cpu);
        std::memset(bytes, 0, static_cast<size_t>(head));
        uint64_t at = head;
        for (const auto &entry : p.stage_templates) {
            if (entry.first >= pso_count || entry.second.size() > stride) continue;
            const uint64_t va = template_bo.gpu_va + at;
            const uint32_t size = static_cast<uint32_t>(entry.second.size());
            std::memcpy(bytes + at, entry.second.data(), size);
            std::memcpy(bytes + entry.first * 16u, &va, sizeof(va));
            std::memcpy(bytes + entry.first * 16u + 8u, &size, sizeof(size));
            at += stride;
        }
        template_table_va = template_bo.gpu_va;
    }
    if (!runner.alloc_buffer(sizeof(NativeIcbRangeParams), false, params_bo, err)) {
        freeAll();
        return gm::native::mtl::make_native_objc_error(
            4, [NSString stringWithFormat:@"ICB params alloc failed: %s", err.c_str()]);
    }
    const bool inherit_bufs = (p.flags & NATIVE_ICB_FLAG_INHERIT_BUFFERS) != 0u;
    uint64_t parent_va = runner.zero_page_va();
    if (inherit_bufs) {
        if (!runner.alloc_buffer(kNativeIcbMaxBufferBindings * sizeof(uint64_t), false,
                                 parent_bo, err)) {
            freeAll();
            return gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"ICB parent buffers alloc failed: %s", err.c_str()]);
        }
        uint64_t pvas[kNativeIcbMaxBufferBindings] = {};
        for (size_t i = 0; i < p.parent_vas.size() && i < kNativeIcbMaxBufferBindings; ++i) {
            pvas[i] = p.parent_vas[i];
        }
        std::memcpy(parent_bo.cpu, pvas, sizeof(pvas));
        parent_va = parent_bo.gpu_va;
    }

    NativeIcbExpandPlanRequest req{};
    req.flags = p.flags;
    req.direct_location = p.direct_location;
    req.direct_length = p.direct_length;
    req.max_commands = p.max_commands;
    req.max_commands_per_ib = cmds_per_ib;
    req.pso_table_count = pso_count;
    req.parent_pso_id = p.parent_pso_id;
    req.allowed_cmd_mask = p.allowed_mask;
    req.parent_buffer_count = inherit_bufs ? kNativeIcbMaxBufferBindings : 0u;
    req.compute_heap_value = core.resourceHeap.user_value(runner.zero_page_va());
    req.icb_slots_va = p.icb_va;
    req.icb_slots_bytes =
        static_cast<uint64_t>(p.max_commands) * sizeof(NativeIcbComputeSlot);
    req.pso_table_va = core.icbPsoTableBO.gpu_va;
    req.pso_table_bytes =
        static_cast<uint64_t>(pso_count) * sizeof(NativeIcbComputePsoMirror);
    const bool indirect_sizes = (p.flags & NATIVE_ICB_FLAG_INDIRECT_SIZES) != 0u;
    req.indirect_range_va = use_indirect || indirect_sizes ? p.indirect_range_va : 0ull;
    req.indirect_range_bytes = use_indirect ? sizeof(NativeIcbIndirectRange)
                               : indirect_sizes ? kNativeIcbIndirectSizesBytes : 0u;
    req.out_ib_base_va = out_ib_bo.gpu_va;
    req.out_ib_budget_bytes = need_ib_bytes;
    req.out_stage_table_base_va = stage_bo.gpu_va;
    req.out_stage_table_bytes = stage_bytes;
    req.draw_stage_stride_bytes = static_cast<uint32_t>(stride);
    req.stage_template_table_va = template_table_va;
    req.zero_page_va = runner.zero_page_va();
    req.zero_page_bytes = 4096ull;

    NativeIcbExpandDispatchPlan plan{};
    const auto pst = native_icb_plan_compute_expand(prof, req, plan);
    if (pst != NativeIcbStatus::Ok) {
        freeAll();
        return gm::native::mtl::make_native_objc_error(
            4, [NSString stringWithFormat:@"ICB expand plan failed: %s",
                                          native_icb_status_name(pst)]);
    }
    if (plan.is_noop || plan.output_slot_count == 0u) {
        freeAll();
        return nil;
    }

    std::memcpy(params_bo.cpu, &plan.params, sizeof(plan.params));
    std::atomic_thread_fence(std::memory_order_release);

    NativeDispatchSpec exp_d{};
    exp_d.kernel = &core.icbExpandKernel;
    exp_d.threads[0] = plan.threads[0];
    exp_d.threads[1] = plan.threads[1];
    exp_d.threads[2] = plan.threads[2];
    exp_d.groups[0] = plan.groups[0];
    exp_d.groups[1] = plan.groups[1];
    exp_d.groups[2] = plan.groups[2];
    exp_d.buffer_vas = {params_bo.gpu_va, parent_va};
    NativeSubmitOptions exp_opts;
    exp_opts.force_async_submit = true;
    uint64_t exp_seq = 0ull;
    NativeSubmitResult eres = runner.run_dispatches_async({exp_d}, exp_opts, exp_seq);
    if (!eres.ok) {
        freeAll();
        return gm::native::mtl::make_native_objc_error(
            4, [NSString stringWithFormat:@"ICB expander dispatch failed: %s", eres.error.c_str()]);
    }

    /* The expanded IB goes to the same ring behind the expander: its start barrier
     * holds the CP until the packets are written and visible, so nothing waits here. */
    const uint32_t chunk0_slots =
        std::min<uint32_t>(plan.commands_per_ib, plan.output_slot_count);
    const uint32_t chunk0_dw =
        chunk0_slots * kNativeIcbComputeSlotPm4Dwords +
        (plan.ib_chunk_count > 1u ? kNativeIcbChainTailDwords : 0u);
    const uint32_t max_scratch = core.icbMaxScratchBytesPerWave;
    NativeSubmitResult xres = runner.run_external_compute_ib(
        out_ib_bo.gpu_va, chunk0_dw, max_scratch, 5000000000ull,
        /*wait_for_completion=*/false);
    if (!xres.ok || xres.seqno == 0ull) {
        const std::string e = xres.ok ? "missing completion ticket" : xres.error;
        if (exp_seq != 0ull) deferAllUntil(exp_seq); else freeAll();
        return gm::native::mtl::make_native_objc_error(
            4, [NSString stringWithFormat:@"ICB external IB execution failed: %s", e.c_str()]);
    }
    out_seq = xres.seqno;
    deferAllUntil(xres.seqno);
    return nil;
}

} // namespace gm::native::objc_detail

namespace gm::native::mtl {

gm::native::NativeIsaDiskCache *ensure_disk_cache_locked(GarnetDeviceCore &core, bool isWs) {
    /* Caller holds core.diskCacheMutex. */
    if (!gm::native::native_disk_cache_ready(isWs, std::getenv("GARNET_NATIVE_DISK_CACHE"))) {
        return nullptr;
    }
    if (core.diskCacheInitDone) {
        return (core.diskCache && core.diskCache->is_initialized()) ? core.diskCache.get() : nullptr;
    }
    core.diskCacheInitDone = true;

    std::string darwinCacheDir;
#if defined(_CS_DARWIN_USER_CACHE_DIR)
    {
        char stackBuf[PATH_MAX];
        const size_t need = ::confstr(_CS_DARWIN_USER_CACHE_DIR, stackBuf, sizeof(stackBuf));
        if (need > 0u && need <= sizeof(stackBuf)) {
            darwinCacheDir = stackBuf;
        } else if (need > sizeof(stackBuf)) {
            std::string dyn(need, '\0');
            if (::confstr(_CS_DARWIN_USER_CACHE_DIR, dyn.data(), dyn.size()) == need) {
                if (!dyn.empty() && dyn.back() == '\0') dyn.pop_back();
                darwinCacheDir = std::move(dyn);
            }
        }
    }
#endif
    std::string fallbackDir;
    NSArray<NSString *> *paths =
        NSSearchPathForDirectoriesInDomains(NSCachesDirectory, NSUserDomainMask, YES);
    if (paths.count > 0 && paths[0].UTF8String) {
        fallbackDir = paths[0].UTF8String;
    }
    const std::string rootDir = gm::native::resolve_native_disk_cache_root(
        std::getenv("GARNET_NATIVE_DISK_CACHE_DIR"),
        darwinCacheDir.empty() ? nullptr : darwinCacheDir.c_str(),
        fallbackDir.empty() ? nullptr : fallbackDir.c_str());
    if (rootDir.empty()) {
        return nullptr;
    }

    NSBundle *mainBundle = [NSBundle mainBundle];
    const char *bid = (mainBundle.bundleIdentifier.UTF8String && mainBundle.bundleIdentifier.length > 0)
                          ? mainBundle.bundleIdentifier.UTF8String
                          : "unknown.bundle";
    const char *exePath = (mainBundle.executablePath.UTF8String && mainBundle.executablePath.length > 0)
                              ? mainBundle.executablePath.UTF8String
                              : "unknown.exe";
    /* shortcut: derive identity from executable path + uid until Security.framework
     * is linked for SecCodeCopySelf code-signature identity hashing. */
    const std::string build = gm::native::native_disk_cache_build_identity();
    if (build.empty()) {
        return nullptr;
    }
    const std::string identity = std::string(exePath) + "|uid=" +
        std::to_string(static_cast<unsigned long>(::getuid())) + "|" + build;

    auto cache = std::make_unique<gm::native::NativeIsaDiskCache>();
    std::string err;
    if (!cache->init(rootDir, bid, identity, err)) {
        return nullptr;
    }
    core.diskCache = std::move(cache);
    return core.diskCache.get();
}

static gm::native::Nmairpk1Reader *ensure_shader_pack_locked(
    const std::shared_ptr<GarnetDeviceCore> &core) {
    /* Caller holds core->shaderPackMutex. Read-only mount; never writes or throws on miss/sandbox. */
    if (!core) {
        return nullptr;
    }
    if (core->shaderPackInitDone) {
        return (core->shaderPack && core->shaderPack->is_loaded()) ? core->shaderPack.get() : nullptr;
    }
    core->shaderPackInitDone = true;

    std::string bundleDefault;
    NSBundle *selfBundle = [NSBundle bundleForClass:[GarnetNativeBuffer class]];
    if (selfBundle && selfBundle.resourcePath.UTF8String) {
        bundleDefault = std::string(selfBundle.resourcePath.UTF8String) +
                        "/garnet-system-shaders.nmairpk1";
    }
    const std::string packPath = gm::native::resolve_nmairpk1_pack_path(
        std::getenv("GARNET_NATIVE_SHADER_PACK"),
        bundleDefault.empty() ? nullptr : bundleDefault.c_str());
    if (packPath.empty()) {
        return nullptr;
    }

    gm::native::ba::ArchiveEnv env{};
    if (![GarnetNativeBinaryArchive gmArchiveEnvForCore:core outEnv:env error:nil]) {
        return nullptr;
    }
    char osBuild[64] = {};
    size_t osBuildLen = sizeof(osBuild) - 1u;
    if (::sysctlbyname("kern.osversion", osBuild, &osBuildLen, nullptr, 0u) != 0) {
        osBuild[0] = '\0';
    }

    gm::native::Nmairpk1ReadPolicy policy{};
    policy.require_root_owned = true;
    policy.forbid_group_or_world_writable = true;
    policy.verify_identity = true;
    policy.expected_identity.gfx_level = env.gfx_level;
    policy.expected_identity.garnet_abi_version = env.garnet_abi_version;
    policy.expected_identity.macos_build = osBuild;
    policy.expected_identity.compiler_abi_sha256 =
        gm::native::compute_nmairpk1_compiler_abi_hash(
            env.compiler_info_digest, env.mesa_commit, 0ull, env.garnet_abi_version);

    auto reader = std::make_unique<gm::native::Nmairpk1Reader>();
    if (reader->load_from_file(packPath, policy, nullptr) != gm::native::Nmairpk1Status::Ok) {
        return nullptr;
    }
    core->shaderPack = std::move(reader);
    return core->shaderPack.get();
}

bool lookup_shader_pack_entry(const std::shared_ptr<GarnetDeviceCore> &core,
                              const std::string &functionName,
                              const gm::native::Sha256Digest &variantKey,
                              gm::native::Nmairpk1Stage wantStage,
                              gm::native::Nmairpk1FunctionRecord &outRecord) {
    outRecord = {};
    if (!core || functionName.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> spLock(core->shaderPackMutex);
    gm::native::Nmairpk1Reader *reader = ensure_shader_pack_locked(core);
    if (!reader || !reader->find(functionName, variantKey, outRecord)) {
        return false;
    }
    if (outRecord.stage != wantStage) {
        outRecord = {};
        return false;
    }
    return true;
}

static gm::native::PrewarmPsoDiskCache *ensure_prewarm_cache_locked(
    const std::shared_ptr<GarnetDeviceCore> &core,
    bool forWrite) {
    if (!core)
        return nullptr;
    if (!forWrite && !gm::native::pso_prewarm_cache_enabled())
        return nullptr;
    if (forWrite && !gm::native::pso_prewarm_write_enabled())
        return nullptr;
    if (core->prewarmCacheInitDone) {
        if (!core->prewarmCache || !core->prewarmCache->is_initialized())
            return nullptr;
        return (!forWrite || core->prewarmCache->is_writable()) ? core->prewarmCache.get() : nullptr;
    }
    core->prewarmCacheInitDone = true;

    const std::string rootDir = gm::native::resolve_pso_prewarm_dir();
    const std::string build = gm::native::native_disk_cache_build_identity();
    if (rootDir.empty() || build.empty())
        return nullptr;

    gm::native::ba::ArchiveEnv env{};
    if (![GarnetNativeBinaryArchive gmArchiveEnvForCore:core outEnv:env error:nil])
        return nullptr;

    const struct radeon_info *radInfo = nullptr;
    {
        std::lock_guard<std::mutex> runLock(core->runnerMutex);
        if (core->runner && core->runner->is_initialized())
            radInfo = core->runner->radeon_info();
    }
    if (!radInfo)
        return nullptr;

    gm::native::PrewarmCacheIdentity id{};
    id.family = static_cast<uint32_t>(radInfo->family);
    id.chip_rev = radInfo->chip_rev;
    id.gfx_level = env.gfx_level;
    id.garnet_abi_version = env.garnet_abi_version;
    id.compiler_info_digest = env.compiler_info_digest;

    auto cache = std::make_unique<gm::native::PrewarmPsoDiskCache>();
    std::string err;
    /* The first call is always a lookup, and the handle it opens is the one later stores use. */
    const bool ok = gm::native::pso_prewarm_write_enabled() ? cache->init_writable(rootDir, id, build, err)
                                                            : cache->init_readonly(rootDir, id, build, err);
    if (!ok)
        return nullptr;
    core->prewarmCache = std::move(cache);
    return core->prewarmCache.get();
}

bool lookup_prewarm_pso_entry(const std::shared_ptr<GarnetDeviceCore> &core,
                              const gm::native::Sha256Digest &key,
                              gm::native::IsaCacheEntry &outEntry) {
    outEntry = {};
    if (!core || !gm::native::pso_prewarm_cache_enabled())
        return false;
    std::lock_guard<std::mutex> dcLock(core->diskCacheMutex);
    auto *pc = ensure_prewarm_cache_locked(core, /*forWrite=*/false);
    return pc && pc->get(key, outEntry) == gm::native::CacheStatus::Ok;
}

void store_prewarm_pso_entry(const std::shared_ptr<GarnetDeviceCore> &core,
                             const gm::native::IsaCacheEntry &entry) {
    if (!core || !gm::native::pso_prewarm_write_enabled())
        return;
    std::lock_guard<std::mutex> dcLock(core->diskCacheMutex);
    if (auto *pc = ensure_prewarm_cache_locked(core, /*forWrite=*/true)) {
        (void)pc->put(entry, nullptr);
    }
}

static bool build_compute_disk_cache_key(
    const std::shared_ptr<GarnetDeviceCore> &core,
    GarnetNativeFunction *function,
    NSData *bc,
    NSString *entry,
    const uint32_t ls[3],
    bool partial,
    bool rtSidecar,
    bool supportIcb,
    bool threadGroupSizeIsMultiple,
    uint64_t maxCallStackDepth,
    gm::native::ba::ArchiveEnv &outEnv,
    gm::native::Sha256Digest &outKey,
    const std::vector<std::string> *linkedNames = nullptr,
    const std::unordered_map<std::string, std::vector<std::string>> *linkedGroups = nullptr,
    const std::vector<gm::native::NativeExternalLinkedTarget> *externalTargets = nullptr) {
    if (!core || !function || !bc || bc.length == 0 || !entry || entry.length == 0) {
        return false;
    }
    if (![GarnetNativeBinaryArchive gmArchiveEnvForCore:core outEnv:outEnv error:nil]) {
        return false;
    }
    gm::native::IsaCacheKeyInput in;
    in.air_bitcode = static_cast<const uint8_t *>(bc.bytes);
    in.air_bitcode_size = static_cast<size_t>(bc.length);
    in.function_name = entry.UTF8String ?: "";
    in.gfx_level = outEnv.gfx_level;
    in.compiler_info_digest = outEnv.compiler_info_digest;
    in.mesa_commit = outEnv.mesa_commit;
    in.garnet_abi_version = outEnv.garnet_abi_version;
    const auto &fcs = [function gmFuncConstants];
    in.function_constants.reserve(fcs.size());
    for (const auto &b : fcs) {
        gm::native::FunctionConstantEntry fe;
        fe.index = b.index;
        fe.type = b.type;
        const size_t n = std::min<size_t>(b.size, sizeof(b.data));
        fe.data.assign(b.data, b.data + n);
        in.function_constants.push_back(std::move(fe));
    }
    const gm::native::Sha256Digest baseKey = gm::native::compute_isa_cache_key(in);
    std::vector<gm::native::ComputeLinkedTargetKey> extKeys;
    if (externalTargets && !externalTargets->empty()) {
        extKeys.reserve(externalTargets->size());
        for (const auto &et : *externalTargets) {
            gm::native::ComputeLinkedTargetKey k;
            k.bitcode = et.bitcode.empty() ? nullptr : et.bitcode.data();
            k.bitcode_size = et.bitcode.size();
            k.entry_name = et.entry_name;
            k.link_name = et.link_name;
            k.func_constants.reserve(et.func_constants.size());
            for (const auto &fc : et.func_constants) {
                gm::native::FunctionConstantEntry fe;
                fe.index = fc.index;
                fe.type = fc.type;
                const size_t n = std::min<size_t>(fc.size, sizeof(fc.data));
                fe.data.assign(fc.data, fc.data + n);
                k.func_constants.push_back(std::move(fe));
            }
            extKeys.push_back(std::move(k));
        }
    }
    static const std::vector<std::string> kEmptyNames;
    static const std::unordered_map<std::string, std::vector<std::string>> kEmptyGroups;
    const gm::native::Sha256Digest descKey = gm::native::derive_compute_descriptor_cache_key(
        baseKey, supportIcb, threadGroupSizeIsMultiple, maxCallStackDepth,
        linkedNames ? *linkedNames : kEmptyNames,
        linkedGroups ? *linkedGroups : kEmptyGroups,
        extKeys);
    outKey = gm::native::derive_compute_variant_cache_key(
        descKey, ls, partial, false, rtSidecar);
    return true;
}

GarnetDeviceCore::GarnetDeviceCore() = default;

GarnetDeviceCore::~GarnetDeviceCore() {
    externalFenceCache.clear();
    inMemRenderPsoCache.clear();
    inMemComputePsoCache.clear();
    {
        std::lock_guard<std::mutex> pLock(pretranslateMutex);
        if (pretranslatePool) {
            pretranslatePool->shutdown();
            pretranslatePool.reset();
        }
    }
    {
        std::scoped_lock gLock(gfxMutex, recycledRenderPoolMutex);
        recycledRenderPools.clear();
        renderArenaPool.destroy_idle([this](gm::native::NativeBo &bo) {
            if (gfxRunner) {
                gfxRunner->free_buffer(bo);
            }
        });
    }
    if (runner) {
        std::vector<std::function<void()>> cbs;
        {
            std::lock_guard<std::mutex> lock(runnerMutex);
            deferredBoQueue.drain_all(
                [this](gm::native::NativeBuffer &b) { runner->free_buffer(b); }, cbs);
            for (auto &bo : stagingChunkBOs) {
                runner->free_buffer(bo);
            }
            stagingChunkBOs.clear();
            resourceHeap.destroy(*runner);
            if (icbPsoTableBO.gpu_va != 0ull) {
                runner->free_buffer(icbPsoTableBO);
            }
        }
        for (auto &cb : cbs) cb();
    }
}

static gm::native::MultiRingFence snapshot_submitted_rings(const GarnetDeviceCore &core) {
    return {
        core.lastSubmittedComputeSeq.load(std::memory_order_acquire),
        core.lastSubmittedSdmaSeq.load(std::memory_order_acquire),
        core.lastSubmittedGfxSeq.load(std::memory_order_acquire),
        core.lastSubmittedGfxCompSeq.load(std::memory_order_acquire),
    };
}

struct KextPollSweepState {
    uint64_t busyCompute = 0ull;
    uint64_t busySdma = 0ull;
    uint64_t busyGfx = 0ull;
    uint64_t busyGfxComp = 0ull;
};

static bool poll_kext_seq_nonblocking(uint64_t seq,
                                      uint64_t &busyWatermark,
                                      const std::function<bool(uint64_t, std::string &)> &tryWait0) {
    if (seq == 0ull || gm::native::DualTagRetiredSeq::is_umq(seq)) return false;
    if (busyWatermark != 0ull && seq >= busyWatermark) return false;
    std::string werr;
    if (tryWait0(seq, werr)) return true;
    busyWatermark = (busyWatermark == 0ull) ? seq : std::min<uint64_t>(busyWatermark, seq);
    return false;
}

static bool ring_fence_satisfied(const GarnetDeviceCore &core,
                                 const gm::native::MultiRingFence &f,
                                 KextPollSweepState &poll) {
    if (f.compute_seq != 0ull && core.runner && !core.runner->is_seq_retired(f.compute_seq) &&
        !poll_kext_seq_nonblocking(f.compute_seq, poll.busyCompute,
            [&core](uint64_t s, std::string &e) { return core.runner->wait_seqno(s, 0ull, e); })) {
        return false;
    }
    if (f.sdma_seq != 0ull && core.runner && !core.runner->is_sdma_seq_retired(f.sdma_seq) &&
        !poll_kext_seq_nonblocking(f.sdma_seq, poll.busySdma,
            [&core](uint64_t s, std::string &e) { return core.runner->wait_sdma_seqno(s, 0ull, e); })) {
        return false;
    }
    if (f.gfx_seq != 0ull && core.gfxRunner && !core.gfxRunner->is_seq_retired(f.gfx_seq) &&
        !poll_kext_seq_nonblocking(f.gfx_seq, poll.busyGfx,
            [&core](uint64_t s, std::string &e) { return core.gfxRunner->wait_seqno(s, 0ull, e); })) {
        return false;
    }
    if (f.gfx_comp_seq != 0ull && core.gfxRunner &&
        !core.gfxRunner->is_comp_seq_retired(f.gfx_comp_seq) &&
        !poll_kext_seq_nonblocking(f.gfx_comp_seq, poll.busyGfxComp,
            [&core](uint64_t s, std::string &e) { return core.gfxRunner->wait_comp_seqno(s, 0ull, e); })) {
        return false;
    }
    return true;
}

void retire_or_defer_buffer(GarnetDeviceCore &core,
                            gm::native::NativeBuffer &bo,
                            std::function<void()> onRetire) {
    if (bo.gpu_va == 0ull && !bo.bo_opaque) {
        if (onRetire) onRetire();
        return;
    }
    std::vector<std::function<void()>> cbs;
    {
        std::lock_guard<std::mutex> lock(core.runnerMutex);
        if (!core.runner) {
            bo = {};
            if (onRetire) cbs.push_back(std::move(onRetire));
        } else {
            const auto submitted = snapshot_submitted_rings(core);
            const bool forceDefer =
                core.submitInFlight.load(std::memory_order_acquire) > 0u;
            KextPollSweepState poll{};
            core.deferredBoQueue.enqueue_or_free_if(
                bo, submitted,
                [&core, &poll](const gm::native::MultiRingFence &f) {
                    return ring_fence_satisfied(core, f, poll);
                },
                [&core](gm::native::NativeBuffer &b) { core.runner->free_buffer(b); },
                cbs, std::move(onRetire), forceDefer);
        }
    }
    for (auto &cb : cbs) cb();
}

void reclaim_deferred_buffers(GarnetDeviceCore &core) {
    std::vector<std::function<void()>> cbs;
    {
        std::lock_guard<std::mutex> lock(core.runnerMutex);
        if (core.runner && core.deferredBoQueue.pending_count() > 0u) {
            KextPollSweepState poll{};
            core.deferredBoQueue.reclaim_if(
                [&core, &poll](const gm::native::MultiRingFence &f) {
                    return ring_fence_satisfied(core, f, poll);
                },
                [&core](gm::native::NativeBuffer &b) { core.runner->free_buffer(b); },
                cbs);
        }
    }
    for (auto &cb : cbs) cb();
}

bool ensure_gfx_runner(GarnetDeviceCore &core, std::string &out_error) {
    if (core.gfxRunner && core.gfxRunner->is_initialized()) {
        return true;
    }
    if (!core.gfxRunner) {
        core.gfxRunner = std::make_unique<gm::native::NativeGfxRunner>();
    }
    if (!core.gfxRunner->init(core.runner ? core.runner->border_color_va() : 0ull, out_error)) {
        core.gfxRunner.reset();
        return false;
    }
    return true;
}

NSError *make_native_objc_error(NSInteger code, NSString *detail) {
    /* Code 1 matches GMNativeMetalErrorUnsupported. */
    if (code >= 4) {
        /* NSLog hides the text on other people's Macs, and a crash of WindowServer leaves nothing else. */
        os_log(OS_LOG_DEFAULT, "GarnetNative error code=%ld detail=%{public}@", (long)code,
               detail ?: @"native metal error");
    }
    return [NSError errorWithDomain:GM_NATIVE_METAL_ERROR_DOMAIN_INTERNAL
                               code:code
                           userInfo:@{
                               NSLocalizedDescriptionKey : detail ?: @"native metal error",
                               @"GarnetNativeStatus" : (code == 1) ? @"UNSUPPORTED" : @"ERROR",
                           }];
}

static MTLFunctionType air_stage_to_mtl_type(nm::air::AirStage stage) {
    switch (stage) {
    case nm::air::AirStage::Vertex:       return MTLFunctionTypeVertex;
    case nm::air::AirStage::Fragment:     return MTLFunctionTypeFragment;
    case nm::air::AirStage::Compute:      return MTLFunctionTypeKernel;
    case nm::air::AirStage::Visible:      return MTLFunctionTypeVisible;
    case nm::air::AirStage::Intersection: return MTLFunctionTypeIntersection;
    case nm::air::AirStage::Mesh:
        return static_cast<MTLFunctionType>(gm::native::mtl::MtlFunctionType::Mesh);
    case nm::air::AirStage::Object:
        return static_cast<MTLFunctionType>(gm::native::mtl::MtlFunctionType::Object);
    default:                              return MTLFunctionTypeKernel;
    }
}

static_assert(ComputeImageTable::logOffset == nm::air::kNmStageTableLogBase);
static_assert(ComputeImageTable::numGroupsOffset == nm::air::kNmStageTableNumWorkgroupsBase);
static_assert(ComputeImageTable::localSizeOffset == nm::air::kNmStageTableLocalSizeBase);
static_assert(nm::air::kNmStageTableLocalSizeBase + 12u <=
              gm::native::kNativeIcbStageTableStrideBytes);
static_assert(nm::air::kNmStageTableTotalBytes <=
              gm::native::kNativeIcbStageTableStrideBytes);

static std::shared_ptr<const NativeKernelBindings> unpack_bindings(const ba::ArchiveComputePayload &payload) {
    auto out = std::make_shared<NativeKernelBindings>();
    return NativeKernelBindings::from_words(payload.bindings, *out) ? out : nullptr;
}

static_assert(ComputeTensorBindings::kInt4 == nm::air::kNmAirTensorInt4 &&
              ComputeTensorBindings::kUint4 == nm::air::kNmAirTensorUint4);

static ComputeResources compute_resources(const nm::air::AirModule &mod,
                                          const nm::air::AirEntryPointMeta &entry) {
    using nm::air::AirArgKind;
    ComputeResources r;
    if (entry.stage != nm::air::AirStage::Compute) return r;
    std::vector<nm::air::NmAirTensorSlotInfo> tensors;
    if (!nm::air::classify_entry_tensor_slots(mod, entry, tensors, nullptr))
        r.unsupported = true;
    for (const auto &t : tensors) {
        const bool descriptor = t.kind == nm::air::NM_AIR_TENSOR_SLOT_GPU_DESCRIPTOR_272;
        if ((!descriptor && t.kind != nm::air::NM_AIR_TENSOR_SLOT_DATA_VA) ||
            !r.tensors.add(t.metal_index, t.rank, t.element_type, t.element_bytes, descriptor))
            r.unsupported = true;
    }
    uint32_t bufRoCand = 0u;
    uint32_t bufRwSlots = 0u;
    for (const auto &arg : entry.inputs) {
        if (arg.unused) continue;
        if (arg.kind == AirArgKind::ArgumentBuffer) r.hasArgumentBuffer = true;
        if (arg.kind == AirArgKind::Buffer) {
            if (arg.has_location_index &&
                arg.location_index < gm::native::kNativeMtl4MaxBindings &&
                arg.location_index_global_val_id == UINT32_MAX &&
                arg.array_length == 1u) {
                const uint32_t bit = 1u << arg.location_index;
                if (arg.address_space == 2u || arg.access == 1u) {
                    bufRoCand |= bit;
                } else {
                    bufRwSlots |= bit;
                }
            }
            continue;
        }
        if (arg.kind != AirArgKind::Texture && arg.kind != AirArgKind::Sampler) continue;
        r.hasImages = true; /* slots and types: the compiled kernel's NativeKernelBindings */
    }
    r.bufferWriteMask = bufRwSlots;
    r.bufferReadOnlyMask = (!r.hasArgumentBuffer && !r.unsupported) ? (bufRoCand & ~bufRwSlots) : 0u;
    r.hasInlineSamplers = !mod.inline_sampler_global_idx.empty();
    return r;
}

} // namespace gm::native::mtl

/* -------------------------------------------------------------------------
 * GarnetNativeBuffer
 * ------------------------------------------------------------------------- */

#if defined(__APPLE__)
static bool darwin_vm_recurse_step(void *,
                                   uint64_t &in_out_addr,
                                   uint32_t &in_out_depth,
                                   gm::native::HostVmRecurseEntry &out_entry) {
    mach_vm_address_t r_addr = static_cast<mach_vm_address_t>(in_out_addr);
    mach_vm_size_t r_size = 0;
    natural_t depth = static_cast<natural_t>(in_out_depth);
    vm_region_submap_info_data_64_t info{};
    mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
    const kern_return_t kr = mach_vm_region_recurse(
        mach_task_self(), &r_addr, &r_size, &depth,
        reinterpret_cast<vm_region_recurse_info_t>(&info), &count);
    if (kr != KERN_SUCCESS) {
        return false;
    }
    in_out_addr = static_cast<uint64_t>(r_addr);
    in_out_depth = static_cast<uint32_t>(depth);
    out_entry.addr = static_cast<uint64_t>(r_addr);
    out_entry.size = static_cast<uint64_t>(r_size);
    out_entry.readable = (info.protection & VM_PROT_READ) != 0;
    out_entry.writable = (info.protection & VM_PROT_WRITE) != 0;
    out_entry.is_submap = (info.is_submap != 0);
    out_entry.external_pager = (info.external_pager != 0);
    return true;
}
#endif

bool gm::native::mtl::probe_host_range_props(const void *ptr,
                                             uint64_t length,
                                             gm::native::HostVmRangeProps &out_props,
                                             std::string &out_error) {
    out_props = {};
#if defined(__APPLE__)
    static constexpr uint32_t kMaxVmSubmapDepth = 32u;
    const uint64_t start = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ptr));
    return gm::native::probe_host_vm_range_props(
        start, length, kMaxVmSubmapDepth, darwin_vm_recurse_step, nullptr,
        out_props, out_error);
#else
    (void)ptr;
    (void)length;
    out_error = "UNSUPPORTED: host VM protection probing requires Darwin";
    return false;
#endif
}

static bool probe_host_range_readonly(const void *ptr,
                                      uint64_t length,
                                      bool &out_read_only,
                                      std::string &out_error) {
    gm::native::HostVmRangeProps props{};
    if (!gm::native::mtl::probe_host_range_props(ptr, length, props, out_error)) {
        out_read_only = false;
        return false;
    }
    out_read_only = props.any_read_only;
    return true;
}

@implementation GarnetNativeBuffer {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    GarnetNativeHeap *_parentHeap;
    uint64_t _heapHandle;
    NSUInteger _heapOffset;
    gm::native::NativeBuffer _bo;
    NSUInteger _logicalLength;
    MTLStorageMode _storageMode;
    MTLCPUCacheMode _cpuCacheMode;
    MTLResourceOptions _options;
    BOOL _aliasable;
    void *_noCopyUserPtr;
    void (^_noCopyDeallocator)(void *, NSUInteger);
    BOOL _noCopyPromotedVram;
    gm::native::NativePurgeableTracker _purgeableState;
    std::mutex _purgeableMu;
    gm::native::NativeBuffer _vramBo;
    gm::native::NativeManagedBufferState _managedState;
    std::mutex _managedMu;
    std::condition_variable _managedUploadDone;
    bool _managedUploading; /* guarded by _managedMu */
    bool _contentsExposed;  /* guarded by _managedMu */
    bool _sharedGpuVaBound; /* guarded by _managedMu */
    std::atomic<bool> _sharedGpuWritten;
    bool _hasCpuInitBytes;
    std::shared_ptr<gm::native::NativeTimelineEvent> _managedUploadTimeline; /* guarded by _managedMu */
    std::shared_ptr<gm::native::mtl::SparseResource> _sparse;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                               length:(NSUInteger)length
                                bytes:(nullable const void *)bytes
                              options:(MTLResourceOptions)options
                                error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!core) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(2, @"device core is null");
        }
        return nil;
    }

    const bool isFullBar = (core->barInfo.bar_class == gm::native::BarClass::FullBar);
    gm::native::mtl::BufferAllocDecision dec;
    std::string err;
    static const bool kIsWs = gm::native::mtl::is_current_process_window_server();
    static const bool kAllowSharedVram = gm::native::mtl::shared_vram_env_enabled(
        std::getenv("GARNET_SHARED_VRAM"), std::getenv("GARNET_MLX_VRAM_RESIDENCY"));
    const auto st = gm::native::mtl::validate_buffer_alloc(
        static_cast<uint64_t>(length),
        static_cast<uint64_t>(options),
        core->memoryLimits.max_buffer,
        isFullBar,
        dec,
        err,
        kIsWs,
        kAllowSharedVram);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                gm::native::objc_detail::status_to_err_code(st),
                [NSString stringWithUTF8String:err.c_str()]);
        }
        return nil;
    }
    if (bytes && dec.is_private) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"newBufferWithBytes is invalid for MTLStorageModePrivate");
        }
        return nil;
    }

    static const bool kManagedDualCopyAllowed = gm::native::native_managed_dualcopy_ready(
        kIsWs, std::getenv(gm::native::kManagedDualCopyEnvVar));
    const bool dualCopyOn =
        (dec.storage_mode == gm::native::mtl::MtlStorageMode::Managed) &&
        kManagedDualCopyAllowed &&
        isFullBar &&
        gm::native::managed_dualcopy_length_eligible(static_cast<uint64_t>(length));

    {
        std::lock_guard<std::mutex> lock(core->runnerMutex);
        if (!core->runner || !core->runner->is_initialized()) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(2, @"compute runner not initialized");
            }
            return nil;
        }
        /* Dual-copy Managed shadow always allocates in HOST_CACHED GTT (prefer_vram = false). */
        const bool allocPreferVram = dualCopyOn ? false : dec.prefer_vram;
        const bool ok = dec.is_private
                            ? core->runner->alloc_private_buffer(length, _bo, err, 0ull)
                            : core->runner->alloc_buffer(length, allocPreferVram, _bo, err);
        if (!ok) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    2, [NSString stringWithFormat:@"buffer alloc failed: %s", err.c_str()]);
            }
            return nil;
        }
        core->runner->count_client_resource(_bo);
        if (dualCopyOn) {
            _managedState.init(static_cast<uint64_t>(length), _bo.gpu_va, isFullBar, true);
            if (_managedState.wants_eager_vram_promotion(true)) {
                std::string verr;
                const bool vramOk = isFullBar
                    ? core->runner->alloc_buffer(length, true, _vramBo, verr)
                    : core->runner->alloc_private_buffer(length, _vramBo, verr, 0ull);
                if (vramOk && _vramBo.is_vram) {
                    if (!_managedState.attach_vram(_vramBo.gpu_va)) {
                        core->runner->free_buffer(_vramBo);
                    }
                } else if (_vramBo.gpu_va != 0ull) {
                    core->runner->free_buffer(_vramBo);
                }
            }
        }
        {
            /* Count where the GPU reads the buffer, not where its CPU-side half lives. */
            auto &rc = gm::native::mtl::NativeResProfileCounters::instance();
            (_bo.is_vram || _managedState.vram_resident ? rc.buf_vram : rc.buf_gtt)
                .fetch_add(1ull, std::memory_order_relaxed);
        }
    }

    bool cpuWroteInit = bytes != nullptr;
    if (bytes && _bo.cpu) {
        _hasCpuInitBytes = true;
        if (_bo.is_vram) {
            gm::native::wc_bar0_memcpy(_bo.cpu, bytes, length);
            gm::native::flush_write_combined_store_fence();
        } else {
            std::memcpy(_bo.cpu, bytes, length);
        }
        if (dualCopyOn) {
            _managedState.record_cpu_dirty_range(0ull, static_cast<uint64_t>(length));
        }
    } else if (_bo.cpu && (_bo.is_stale || _vramBo.is_stale)) {
        gm::native::clear_stale_buffer(_bo, length); /* a new buffer reads as zero */
        cpuWroteInit = true;
        if (dualCopyOn) _managedState.record_cpu_dirty_range(0ull, static_cast<uint64_t>(length));
    }

    _core = std::move(core);
    if (!dec.is_private && _core) {
        _core->gl2CpuWaitEpoch.fetch_add(1ull, std::memory_order_release);
        if (cpuWroteInit) {
            /* Recycled MTYPE_NC VAs carry no GEM_VA ioctl; invalidate GL2 before GPU reads. */
            _core->gl2ExternalDirtyGen.fetch_add(1ull, std::memory_order_release);
        }
    }
    if (_core && _managedState.dual_copy_enabled) {
        _core->managedDualCopyCount.fetch_add(1u, std::memory_order_relaxed);
    }
    _device = device;
    _logicalLength = length;
    _storageMode = static_cast<MTLStorageMode>(dec.storage_mode);
    _cpuCacheMode = static_cast<MTLCPUCacheMode>(dec.cache_mode);
    _options = options;
    std::lock_guard<std::mutex> guard(_core->bufferMutex);
    _core->buffers[_bo.gpu_va].buffer = self;
    if (_vramBo.gpu_va != 0ull) {
        _core->buffers[_vramBo.gpu_va].buffer = self;
    }
    return self;
}

- (nullable instancetype)initWithHeap:(GarnetNativeHeap *)heap
                                 core:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                                   bo:(const gm::native::NativeBuffer &)subBO
                               offset:(NSUInteger)offset
                               length:(NSUInteger)length
                              options:(MTLResourceOptions)options
                           heapHandle:(uint64_t)heapHandle
                                error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!heap || !core || subBO.gpu_va == 0ull || heapHandle == 0ull) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(5, @"invalid heap buffer init arguments");
        }
        return nil;
    }
    _core = std::move(core);
    if (_core && heap.storageMode != MTLStorageModePrivate) {
        _core->gl2CpuWaitEpoch.fetch_add(1ull, std::memory_order_release);
        _core->gl2ExternalDirtyGen.fetch_add(1ull, std::memory_order_release);
    }
    if (_core && _managedState.dual_copy_enabled) {
        _core->managedDualCopyCount.fetch_add(1u, std::memory_order_relaxed);
    }
    _device = device;
    _parentHeap = heap;
    _heapHandle = heapHandle;
    _heapOffset = offset;
    _bo = subBO;
    _logicalLength = length;
    _storageMode = heap.storageMode;
    _cpuCacheMode = static_cast<MTLCPUCacheMode>(options & 0x0Full);
    _options = options;
    _aliasable = NO;
    _managedState.pin_bda(gm::native::BdaPinSite::HeapOrAliased);
    std::lock_guard<std::mutex> guard(_core->bufferMutex);
    _core->buffers[_bo.gpu_va].buffer = self;
    return self;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                          bytesNoCopy:(void *)pointer
                               length:(NSUInteger)length
                              options:(MTLResourceOptions)options
                          deallocator:(void (^ _Nullable)(void *pointer, NSUInteger length))deallocator
                                error:(NSError * _Nullable * _Nullable)error {
    std::string valErr;
    if (!gm::native::mtl::validate_nocopy_buffer_params(
            pointer, static_cast<uint64_t>(length),
            core ? core->memoryLimits.max_buffer : 0ull, valErr)) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, [NSString stringWithUTF8String:valErr.c_str()]);
        }
        return nil;
    }
    const bool isWs = gm::native::mtl::is_current_process_window_server();
    if (core && gm::native::native_host_import_ready(isWs, std::getenv("GARNET_NATIVE_HOST_IMPORT"))) {
        self = [super init];
        if (!self) {
            return nil;
        }
        std::string impErr;
        gm::native::HostVmRangeProps vmProps{};
        if (!gm::native::mtl::probe_host_range_props(pointer, static_cast<uint64_t>(length), vmProps, impErr)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    5, impErr.empty() ? @"host_import VM protection check failed"
                                      : [NSString stringWithUTF8String:impErr.c_str()]);
            }
            return nil;
        }
        static const char *const kRoMmapVramEnv = std::getenv(gm::native::kRoNoCopyVramEnvVar);
        gm::native::NativeBuffer impBo{};
        bool promotedVram = false;
        {
            std::lock_guard<std::mutex> runLock(core->runnerMutex);
            if (!core->runner || !core->runner->is_initialized()) {
                if (error) {
                    *error = gm::native::mtl::make_native_objc_error(5, @"compute runner not initialized");
                }
                return nil;
            }
            /* Run file-backed RO NoCopy VRAM promotion BEFORE plan_host_import_subpage_span
             * so large read-only weights go directly to VRAM without consuming wired RAM. */
            uint64_t freeVramBytes = 0ull;
            std::string infoErr;
            if (!isWs && vmProps.fully_read_only && vmProps.all_external_pager &&
                core->barInfo.bar_class == gm::native::BarClass::FullBar) {
                (void)core->runner->query_kernel_vram_free_bytes(freeVramBytes, infoErr);
            }
            gm::native::RoNoCopyVramPlanInput vplan{};
            vplan.is_window_server = isWs;
            vplan.is_read_only = vmProps.fully_read_only;
            vplan.external_pager = vmProps.all_external_pager;
            vplan.is_full_bar = (core->barInfo.bar_class == gm::native::BarClass::FullBar);
            vplan.length_bytes = static_cast<uint64_t>(length);
            vplan.free_vram_bytes = freeVramBytes;
            vplan.env_override = kRoMmapVramEnv;
            if (gm::native::plan_ro_nocopy_vram_promotion(vplan)) {
                gm::native::NativeBuffer vramBo{};
                std::string vramErr;
                if (core->runner->alloc_buffer(static_cast<uint64_t>(length), true, vramBo, vramErr) &&
                    vramBo.is_vram && vramBo.cpu != nullptr) {
                    vramBo.is_read_only = true;
                    impBo = vramBo;
                    promotedVram = true;
                } else if (vramBo.gpu_va != 0ull) {
                    core->runner->free_buffer(vramBo);
                }
            }
            if (!promotedVram) {
                gm::native::HostImportSpanPlan span{};
                if (!gm::native::plan_host_import_subpage_span(
                        pointer, static_cast<uint64_t>(length),
                        gm::native::kPageBytes, gm::native::kMaxHostImportSpanBytes,
                        span, impErr) ||
                    !core->runner->import_host_buffer(pointer, static_cast<uint64_t>(length),
                                                      vmProps.any_read_only, impBo, impErr)) {
                    if (error) {
                        *error = gm::native::mtl::make_native_objc_error(
                            5, impErr.empty() ? @"host_import failed"
                                              : [NSString stringWithUTF8String:impErr.c_str()]);
                    }
                    return nil;
                }
            }
            core->runner->count_client_resource(impBo);
        }
        if (promotedVram) {
            gm::native::wc_bar0_memcpy(impBo.cpu, pointer, length);
            gm::native::flush_write_combined_store_fence();
        }
        _core = std::move(core);
        if (_core) {
            _core->gl2CpuWaitEpoch.fetch_add(1ull, std::memory_order_release);
            if (promotedVram) {
                _core->gl2ExternalDirtyGen.fetch_add(1ull, std::memory_order_release);
            }
        }
        _device = device;
        _bo = impBo;
        _logicalLength = length;
        _storageMode = MTLStorageModeShared;
        _cpuCacheMode = static_cast<MTLCPUCacheMode>(options & 0x0Full);
        _options = options;
        _aliasable = NO;
        _noCopyUserPtr = pointer;
        _noCopyDeallocator = deallocator ? [deallocator copy] : nil;
        _noCopyPromotedVram = promotedVram ? YES : NO;
        {
            std::lock_guard<std::mutex> guard(_core->bufferMutex);
            _core->buffers[_bo.gpu_va].buffer = self;
        }
        return self;
    }
    if (core) {
        bool readOnly = false;
        std::string probeErr;
        if (!probe_host_range_readonly(pointer, static_cast<uint64_t>(length), readOnly, probeErr) ||
            !readOnly) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    5, probeErr.empty() ? @"writable bytesNoCopy requires host_import"
                                        : [NSString stringWithUTF8String:probeErr.c_str()]);
            }
            return nil;
        }
    }
    self = [self initWithCore:std::move(core)
                       device:device
                       length:length
                        bytes:pointer
                      options:options
                        error:error];
    if (!self) {
        return nil;
    }
    _noCopyUserPtr = pointer;
    _noCopyDeallocator = deallocator ? [deallocator copy] : nil;
    return self;
}

/* Placement sparse: a VA range that MTL4 mapping commands back with heap tiles. */
- (nullable instancetype)initSparseWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                                     device:(GarnetDevice *)device
                                     length:(NSUInteger)length
                                    options:(MTLResourceOptions)options
                                   pageSize:(NSInteger)pageSize {
    self = [super init];
    if (!self) return nil;
    std::string err = "sparse buffers use Private storage";
    if (core && (options & MTLResourceStorageModeMask) == MTLResourceStorageModePrivate)
        _sparse = gm::native::mtl::make_sparse_buffer(core, length, gm::native::mtl::sparse_page_bytes(pageSize),
                                                      err);
    if (!_sparse) {
        NSLog(@"GarnetNative: sparse buffer rejected: %s", err.c_str());
        return nil;
    }
    _core = std::move(core);
    if (_core && _managedState.dual_copy_enabled) {
        _core->managedDualCopyCount.fetch_add(1u, std::memory_order_relaxed);
    }
    _device = device;
    _bo.gpu_va = _sparse->pages.va_base();
    _bo.size = _sparse->pages.geometry().va_bytes;
    _logicalLength = length;
    _storageMode = MTLStorageModePrivate;
    _cpuCacheMode = static_cast<MTLCPUCacheMode>(options & 0x0Full);
    _options = options;
    _managedState.pin_bda(gm::native::BdaPinSite::HeapOrAliased);
    std::lock_guard<std::mutex> guard(_core->bufferMutex);
    _core->buffers[_bo.gpu_va].buffer = self;
    return self;
}

- (std::shared_ptr<gm::native::mtl::SparseResource>)gmSparse { return _sparse; }

- (void)gmRemoveAddress {
    GarnetNativeBuffer *alias = nil, *vramAlias = nil; /* made later; released after the lock */
    if (!_core) return;
    std::lock_guard<std::mutex> guard(_core->bufferMutex);
    const auto it = _core->buffers.find(_bo.gpu_va), end = _core->buffers.end();
    if (it != end && !(alias = it->second.buffer)) _core->buffers.erase(it);
    const auto vit = _core->buffers.find(_vramBo.gpu_va);
    if (vit != end && !(vramAlias = vit->second.buffer)) _core->buffers.erase(vit);
}

- (void)dealloc {
    [self gmRemoveAddress];
    _managedUploadTimeline.reset(); /* before _core, which owns its backend */
    if (_core && _managedState.dual_copy_enabled) {
        _core->managedDualCopyCount.fetch_sub(1u, std::memory_order_relaxed);
    }
    if (_core && _vramBo.gpu_va != 0ull) {
        gm::native::mtl::retire_or_defer_buffer(*_core, _vramBo);
    }
    void (^deallocBlock)(void *, NSUInteger) = _noCopyDeallocator;
    void *userPtr = _noCopyUserPtr;
    NSUInteger logicalLen = _logicalLength;
    _noCopyDeallocator = nil;
    std::function<void()> onRetire;
    if (deallocBlock) {
        onRetire = [deallocBlock, userPtr, logicalLen]() { deallocBlock(userPtr, logicalLen); };
    }
    if (_parentHeap && _heapHandle != 0ull) {
        [_parentHeap gmReleaseAllocHandle:_heapHandle];
        _heapHandle = 0ull;
        _parentHeap = nil;
        if (onRetire) onRetire();
    } else if (_core && _bo.gpu_va != 0ull && !_sparse) {
        gm::native::mtl::retire_or_defer_buffer(*_core, _bo, std::move(onRetire));
    } else if (onRetire) {
        onRetire();
    }
}

- (nullable id)heap {
    return _parentHeap;
}

- (NSUInteger)heapOffset {
    return _heapOffset;
}

- (NSUInteger)allocatedSize {
    return static_cast<NSUInteger>(_sparse ? _sparse->mapped_bytes() : _bo.size);
}

- (void)makeAliasable {
    [self gmPinManagedBda:gm::native::BdaPinSite::HeapOrAliased];
    _aliasable = YES;
    if (_parentHeap && _heapHandle != 0ull) {
        [_parentHeap gmMarkAllocAliasable:_heapHandle];
    }
}

- (BOOL)isAliasable {
    return _aliasable;
}

- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    std::lock_guard<std::mutex> lock(_purgeableMu);
    return static_cast<MTLPurgeableState>(
        _purgeableState.set_state(static_cast<uint32_t>(state)));
}

- (BOOL)doesAliasResource:(id)resource {
    if (resource == self) return YES;
    if (!resource || !_parentHeap || _heapHandle == 0ull) return NO;
    if (![resource respondsToSelector:@selector(heap)] || [resource heap] != _parentHeap) return NO;
    if (![resource respondsToSelector:@selector(gmBaseGpuVA)] || ![resource respondsToSelector:@selector(allocatedSize)]) return NO;
    const uint64_t a0 = [self gmBaseGpuVA];
    const uint64_t a1 = a0 + static_cast<uint64_t>(self.allocatedSize);
    const uint64_t b0 = [resource gmBaseGpuVA];
    const uint64_t b1 = b0 + static_cast<uint64_t>([resource allocatedSize]);
    return (a0 < b1 && b0 < a1) ? YES : NO;
}

- (NSUInteger)length {
    return _logicalLength;
}

- (nullable const void *)gmCpuAddress {
    std::lock_guard<std::mutex> lock(_managedMu);
    return (_noCopyPromotedVram && _noCopyUserPtr != nullptr) ? _noCopyUserPtr : _bo.cpu;
}

- (nullable void *)contents {
    if (_sharedGpuWritten.exchange(false, std::memory_order_relaxed)) {
        gm::native::mtl::move_shared_buffer_for_cpu_read(
            _core.get(), _bo, _managedMu, _contentsExposed,
            {.storage_mode = static_cast<gm::native::StorageMode>(_storageMode), .length_bytes = _logicalLength,
             .gpu_written = true, .is_heap_backed = _parentHeap != nil || _sparse, .is_nocopy = _noCopyUserPtr != nullptr,
             .is_write_combined = _cpuCacheMode == MTLCPUCacheModeWriteCombined});
    }
    std::lock_guard<std::mutex> lock(_managedMu);
    _contentsExposed = true;
    return (_noCopyPromotedVram && _noCopyUserPtr != nullptr) ? _noCopyUserPtr : _bo.cpu;
}

- (uint64_t)gpuAddress {
    [self gmPinManagedBda:gm::native::BdaPinSite::GpuAddressQuery];
    return [self gmBaseGpuVA];
}

- (MTLStorageMode)storageMode {
    return _storageMode;
}

- (MTLCPUCacheMode)cpuCacheMode {
    return _cpuCacheMode;
}

- (MTLResourceOptions)resourceOptions {
    return _options;
}

- (void)didModifyRange:(NSRange)range {
    std::string err;
    const auto st = gm::native::mtl::validate_did_modify_range(
        static_cast<uint64_t>(_logicalLength),
        static_cast<gm::native::mtl::MtlStorageMode>(_storageMode),
        static_cast<uint64_t>(range.location),
        static_cast<uint64_t>(range.length),
        err);
    if (st == gm::native::mtl::MtlStatus::Ok && _bo.cpu) {
        /* Drain write-combining buffers (x86_64 sfence + acquire/release fence) before GPU submit. */
        gm::native::flush_write_combined_store_fence();
        std::lock_guard<std::mutex> lock(_managedMu);
        if (_managedState.dual_copy_enabled) {
            _managedState.record_cpu_dirty_range(
                static_cast<uint64_t>(range.location), static_cast<uint64_t>(range.length));
        }
        if ((!_managedState.dual_copy_enabled || !_managedState.vram_resident) && _core) {
            _core->gl2ExternalDirtyGen.fetch_add(1ull, std::memory_order_release);
        }
    }
}

- (uint64_t)gmBaseGpuVA {
    if (!_core) return _bo.gpu_va;
    {
        std::lock_guard<std::mutex> lock(_managedMu);
        if (!_managedState.dual_copy_enabled) {
            _sharedGpuVaBound = true;
            return _bo.gpu_va;
        }
    }
    bool hasVramHeadroom = true;
    uint32_t vramUsedPct = 0u;
    bool inDemotionWave = false;
    {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (_core->runner && _managedState.dual_copy_enabled) {
            const uint64_t totalVram = _core->barInfo.vram_size_kb * 1024ull;
            const uint64_t usedBytes = _core->runner->client_resource_bytes();
            if (totalVram != 0ull) {
                hasVramHeadroom = usedBytes < totalVram &&
                                  static_cast<uint64_t>(_logicalLength) <= totalVram - usedBytes;
                vramUsedPct = static_cast<uint32_t>(std::min<uint64_t>(
                    100ull, (usedBytes * 100ull) / totalVram));
                inDemotionWave = _core->managedVramHysteresis.update(vramUsedPct);
            }
        }
    }

    bool promote = false;
    gm::native::NativeBuffer demoteBo = {};
    {
        std::lock_guard<std::mutex> lock(_managedMu);
        if (!_managedState.dual_copy_enabled)
            return _bo.gpu_va;
        if (_managedState.vram_resident &&
            _managedState.should_demote_vram(vramUsedPct, inDemotionWave)) {
            if (_managedState.demote_vram()) {
                demoteBo = _vramBo;
                _vramBo = {};
            }
        } else if (!_managedState.vram_resident) {
            promote = _managedState.record_gpu_read(hasVramHeadroom);
        }
    }
    if (demoteBo.gpu_va != 0ull) {
        {
            std::lock_guard<std::mutex> lock(_core->bufferMutex);
            _core->buffers.erase(demoteBo.gpu_va);
        }
        gm::native::mtl::retire_or_defer_buffer(*_core, demoteBo);
    }
    if (promote) {
        gm::native::NativeBuffer candidate = {};
        std::string promoteErr;
        {
            std::lock_guard<std::mutex> runLock(_core->runnerMutex);
            if (_core->runner && _core->runner->alloc_buffer(
                    static_cast<uint64_t>(_logicalLength), true, candidate, promoteErr) &&
                candidate.is_vram) {
                std::lock_guard<std::mutex> lock(_managedMu);
                if (_managedState.attach_vram(candidate.gpu_va)) {
                    _vramBo = candidate;
                    _core->gl2ExternalDirtyGen.fetch_add(1ull, std::memory_order_release);
                    std::lock_guard<std::mutex> mapLock(_core->bufferMutex);
                    _core->buffers[_vramBo.gpu_va].buffer = self;
                    candidate = {};
                }
            }
            if (candidate.gpu_va != 0ull)
                _core->runner->free_buffer(candidate);
        }
    }
    std::lock_guard<std::mutex> lock(_managedMu);
    const uint64_t active = _managedState.dual_copy_enabled
        ? _managedState.active_gpu_va() : _bo.gpu_va;
    if (_managedState.dual_copy_enabled) {
        /* The returned VA is captured into a command stream.  Keep it stable
         * until resource destruction; demotion/promotion must not invalidate a
         * draw that is still in flight or a later draw in the same pass. */
        _managedState.mark_gpu_va_bound();
    }
    return active;
}

- (void)gmPinManagedBda:(gm::native::BdaPinSite)site {
    std::lock_guard<std::mutex> lock(_managedMu);
    _managedState.pin_bda(site);
}

- (BOOL)gmIsManagedDualCopy {
    std::lock_guard<std::mutex> lock(_managedMu);
    return _managedState.dual_copy_enabled ? YES : NO;
}

- (BOOL)gmIsManagedVramResident {
    std::lock_guard<std::mutex> lock(_managedMu);
    return (_managedState.dual_copy_enabled && _managedState.vram_resident) ? YES : NO;
}

- (BOOL)gmConsumeManagedNeedsGl2Inv {
    std::lock_guard<std::mutex> lock(_managedMu);
    return _managedState.consume_gl2_inv() ? YES : NO;
}

- (BOOL)gmSyncManagedUploadIfNeeded:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    gm::native::NativeManagedBufferState::DirtyRange ranges[
        gm::native::kManagedMaxDirtyRanges] = {};
    uint32_t rangeCount = 0u;
    uint64_t srcBase = 0ull, dstBase = 0ull;
    void *shadowCpu = nullptr;
    void *vramCpu = nullptr;
    {
        std::unique_lock<std::mutex> lock(_managedMu);
        /* Another queue may be copying ranges it already took: the buffer is not ready before it ends. */
        _managedUploadDone.wait(lock, [&] { return !_managedUploading; });
        if (!_managedState.consume_upload_ranges(ranges,
                                                 gm::native::kManagedMaxDirtyRanges,
                                                 rangeCount)) {
            return YES;
        }
        srcBase = _bo.gpu_va;
        dstBase = _vramBo.gpu_va;
        shadowCpu = _bo.cpu;
        vramCpu = _vramBo.cpu;
        _managedUploading = true;
    }
    struct UploadEnd {
        GarnetNativeBuffer *buf;
        ~UploadEnd() {
            {
                std::lock_guard<std::mutex> lock(buf->_managedMu);
                buf->_managedUploading = false;
            }
            buf->_managedUploadDone.notify_all();
        }
    } uploadEnd{self};
    if (!_core || srcBase == 0ull || dstBase == 0ull || rangeCount == 0u) {
        std::lock_guard<std::mutex> lock(_managedMu);
        _managedState.restore_upload_ranges(ranges, rangeCount);
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(4, @"Managed SDMA upload invalid backing");
        }
        return NO;
    }
    bool useWcFastPath = shadowCpu != nullptr && vramCpu != nullptr;
    for (uint32_t i = 0u; i < rangeCount; ++i) {
        if (!gm::native::managed_wants_wc_fast_upload(
                ranges[i].length, shadowCpu != nullptr, vramCpu != nullptr)) {
            useWcFastPath = false;
            break;
        }
    }
    if (useWcFastPath) {
        for (uint32_t i = 0u; i < rangeCount; ++i) {
            gm::native::wc_bar0_memcpy(static_cast<uint8_t *>(vramCpu) + ranges[i].offset,
                                       static_cast<const uint8_t *>(shadowCpu) + ranges[i].offset,
                                       static_cast<size_t>(ranges[i].length));
        }
        gm::native::flush_write_combined_store_fence();
        _core->gl2ExternalDirtyGen.fetch_add(1ull, std::memory_order_release);
        std::lock_guard<std::mutex> lock(_managedMu);
        _managedState.mark_upload_completed();
        return YES;
    }
    std::vector<gm::native::NativeComputeRunner::NativeSdmaCopySpec> copies;
    copies.reserve(rangeCount);
    for (uint32_t i = 0u; i < rangeCount; ++i) {
        copies.push_back({srcBase + ranges[i].offset,
                          dstBase + ranges[i].offset,
                          ranges[i].length});
    }
    gm::native::NativeSubmitResult sr{};
    {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (!_core->runner || !_core->runner->is_initialized()) {
            std::lock_guard<std::mutex> lock(_managedMu);
            _managedState.restore_upload_ranges(ranges, rangeCount);
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(2, @"Managed SDMA upload runner unavailable");
            }
            return NO;
        }
        sr = _core->runner->run_sdma_copies(copies);
        if (sr.ok && _core) {
            _core->gl2ExternalDirtyGen.fetch_add(1ull, std::memory_order_release);
            gm::native::mtl::NativeResProfileCounters::instance().managed_sync_uploads.fetch_add(
                1ull, std::memory_order_relaxed);
        }
    }
    if (!sr.ok && shadowCpu && vramCpu) {
        for (uint32_t i = 0u; i < rangeCount; ++i) {
            gm::native::wc_bar0_memcpy(static_cast<uint8_t *>(vramCpu) + ranges[i].offset,
                                       static_cast<const uint8_t *>(shadowCpu) + ranges[i].offset,
                                       static_cast<size_t>(ranges[i].length));
        }
        gm::native::flush_write_combined_store_fence();
        _core->gl2ExternalDirtyGen.fetch_add(1ull, std::memory_order_release);
        sr.ok = true;
    }
    if (!sr.ok) {
        std::lock_guard<std::mutex> lock(_managedMu);
        _managedState.restore_upload_ranges(ranges, rangeCount);
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"Managed SDMA upload failed: %s", sr.error.c_str()]);
        }
        return NO;
    }
    {
        std::lock_guard<std::mutex> lock(_managedMu);
        _managedState.mark_upload_completed();
    }
    return YES;
}

- (void)gmMarkSharedGpuWritten { _sharedGpuWritten.store(true, std::memory_order_relaxed); }

- (void)gmMarkManagedGpuWritten {
    std::lock_guard<std::mutex> lock(_managedMu);
    if (_managedState.dual_copy_enabled) {
        _managedState.mark_gpu_written();
    }
}

- (void)gmRecordManagedGpuDirtyOffset:(uint64_t)offset length:(uint64_t)length {
    std::lock_guard<std::mutex> lock(_managedMu);
    if (_managedState.dual_copy_enabled) {
        _managedState.record_gpu_dirty_range(offset, length);
    }
}

- (BOOL)gmSyncManagedReadbackIfNeeded:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    gm::native::NativeManagedBufferState::DirtyRange ranges[gm::native::kManagedMaxDirtyRanges] = {};
    uint32_t rangeCount = 0u;
    uint64_t srcBase = 0ull, dstBase = 0ull;
    {
        std::lock_guard<std::mutex> lock(_managedMu);
        if (!_managedState.consume_readback_ranges(ranges, gm::native::kManagedMaxDirtyRanges, rangeCount)) {
            return YES;
        }
        srcBase = _vramBo.gpu_va;
        dstBase = _bo.gpu_va;
    }
    if (!_core || srcBase == 0ull || dstBase == 0ull || rangeCount == 0u) {
        std::lock_guard<std::mutex> lock(_managedMu);
        _managedState.restore_readback_ranges(ranges, rangeCount);
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(4, @"Managed SDMA readback invalid backing");
        }
        return NO;
    }
    std::vector<gm::native::NativeComputeRunner::NativeSdmaCopySpec> copies;
    copies.reserve(rangeCount);
    for (uint32_t i = 0u; i < rangeCount; ++i) {
        copies.push_back({srcBase + ranges[i].offset, dstBase + ranges[i].offset, ranges[i].length});
    }
    gm::native::NativeSubmitResult sr{};
    {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (!_core->runner || !_core->runner->is_initialized()) {
            std::lock_guard<std::mutex> lock(_managedMu);
            _managedState.restore_readback_ranges(ranges, rangeCount);
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(2, @"Managed SDMA readback runner unavailable");
            }
            return NO;
        }
        sr = _core->runner->run_sdma_copies(copies);
        if (sr.ok && _core) {
            _core->gl2ExternalDirtyGen.fetch_add(1ull, std::memory_order_release);
            gm::native::mtl::NativeResProfileCounters::instance().managed_sync_readbacks.fetch_add(
                1ull, std::memory_order_relaxed);
        }
    }
    if (!sr.ok && _bo.cpu && _vramBo.cpu) {
        for (uint32_t i = 0u; i < rangeCount; ++i) {
            gm::native::wc_bar0_read_memcpy(
                static_cast<uint8_t *>(_bo.cpu) + ranges[i].offset,
                static_cast<const uint8_t *>(_vramBo.cpu) + ranges[i].offset,
                static_cast<size_t>(ranges[i].length));
        }
        sr.ok = true;
    }
    if (!sr.ok) {
        std::lock_guard<std::mutex> lock(_managedMu);
        _managedState.restore_readback_ranges(ranges, rangeCount);
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"Managed SDMA readback failed: %s", sr.error.c_str()]);
        }
    }
    return sr.ok ? YES : NO;
}

- (BOOL)gmManagedDirtyFitsCpuCopyLocked {
    for (uint32_t i = 0u; i < _managedState.dirty_range_count; ++i) {
        if (!gm::native::managed_wants_wc_fast_upload(
                _managedState.dirty_ranges[i].length, _bo.cpu != nullptr, _vramBo.cpu != nullptr))
            return NO;
    }
    return _managedState.has_cpu_dirty ? YES : NO;
}

- (BOOL)gmTakeManagedUploadForOwner:(const void *)owner
                             copies:(std::vector<gm::native::mtl::BlitCopyItem> *)copies
                            foreign:(BOOL *)foreign
                             shared:(bool *)shared {
    gm::native::NativeManagedBufferState::DirtyRange ranges[gm::native::kManagedMaxDirtyRanges] = {};
    uint32_t count = 0u;
    if (!_core || !copies) return NO;
    std::lock_guard<std::mutex> lock(_managedMu);
    *shared = _managedState.note_queue(owner);
    *foreign = _managedState.has_foreign_async_upload(owner) ? YES : NO;
    if (*foreign || !_managedState.vram_resident || _bo.gpu_va == 0ull || _vramBo.gpu_va == 0ull) return NO;
    if ([self gmManagedDirtyFitsCpuCopyLocked] ||
        !_managedState.begin_async_upload(owner, ranges, gm::native::kManagedMaxDirtyRanges, count))
        return NO;
    for (uint32_t i = 0u; i < count; ++i) {
        gm::native::mtl::BlitCopyItem item;
        item.srcBuf = self;
        item.dstBuf = self;
        item.srcVA = _bo.gpu_va + ranges[i].offset;
        item.dstVA = _vramBo.gpu_va + ranges[i].offset;
        item.size = ranges[i].length;
        item.managedCopy = gm::native::mtl::ManagedCopyKind::Upload;
        item.managedCopyLast = (i + 1u == count);
        copies->push_back(item);
    }
    /* The CPU wrote the source and the copy writes the destination: neither may be read from a stale line. */
    _core->gl2ExternalDirtyGen.fetch_add(1ull, std::memory_order_release);
    _managedState.mark_upload_completed();
    gm::native::mtl::NativeResProfileCounters::instance().managed_gpu_uploads.fetch_add(
        1ull, std::memory_order_relaxed);
    return YES;
}

- (void)gmPublishManagedUploadWithComputeSeq:(uint64_t)computeSeq
                                     sdmaSeq:(uint64_t)sdmaSeq
                                    timeline:(const std::shared_ptr<gm::native::NativeTimelineEvent> &)timeline
                               timelineValue:(uint64_t)timelineValue {
    std::lock_guard<std::mutex> lock(_managedMu);
    _managedUploadTimeline = timelineValue != 0ull ? timeline : nullptr;
    _managedState.publish_async_upload(computeSeq, sdmaSeq, _managedUploadTimeline ? timelineValue : 0ull);
    _managedUploadDone.notify_all();
}

- (void)gmAbandonManagedUpload {
    std::lock_guard<std::mutex> lock(_managedMu);
    _managedState.abandon_async_upload();
    _managedUploadDone.notify_all();
}

- (BOOL)gmOrderManagedUploadForOwner:(const void *)owner
                            repeated:(BOOL *)repeated
                             gpuWait:(gm::native::mtl::ManagedUploadGpuWait *)gpuWait
                           timeoutNS:(uint64_t)timeoutNS
                               error:(NSError * _Nullable * _Nullable)error {
    gm::native::NativeManagedBufferState::AsyncUploadWait wait{};
    {
        std::unique_lock<std::mutex> lock(_managedMu);
        /* Submitting takes the other queue microseconds. The limit is for a queue that itself waits
         * for an event of this one first; its ranges are then copied twice. */
        _managedUploadDone.wait_for(lock, std::chrono::milliseconds(1), [&] {
            return !_managedState.has_unsubmitted_foreign_upload(owner);
        });
        wait = _managedState.order_async_upload(owner);
        *repeated = wait.repeated ? YES : NO;
        if (gpuWait && wait.needed && !wait.repeated && wait.timeline_value != 0ull && _managedUploadTimeline &&
            !_managedUploadTimeline->is_poisoned()) {
            const bool done = _managedUploadTimeline->is_satisfied(wait.timeline_value);
            const bool dirty = _managedState.has_cpu_dirty;
            /* A copy by the CPU would overtake the upload that is still running. */
            if (!done && dirty && (!owner || [self gmManagedDirtyFitsCpuCopyLocked])) {
                wait.timeline_value = 0ull;
            } else if (!done) {
                *gpuWait = {_managedUploadTimeline, wait.timeline_value, dirty};
                gm::native::mtl::NativeResProfileCounters::instance().managed_queue_gpu_waits.fetch_add(
                    1ull, std::memory_order_relaxed);
                /* This queue uploads the new ranges behind that wait, so others now wait for it. */
                if (dirty) _managedState.finish_async_upload(wait);
                return YES;
            } else {
                _managedState.finish_async_upload(wait);
                return YES;
            }
        }
    }
    if (!wait.needed || !_core || !_core->runner) return YES;
    gm::native::mtl::NativeResProfileCounters::instance().managed_queue_cpu_waits.fetch_add(
        1ull, std::memory_order_relaxed);
    std::string err;
    if ((wait.compute_seq != 0ull && !_core->runner->wait_seqno(wait.compute_seq, timeoutNS, err)) ||
        (wait.sdma_seq != 0ull && !_core->runner->wait_sdma_seqno(wait.sdma_seq, timeoutNS, err))) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"Managed upload of another queue did not finish: %s", err.c_str()]);
        }
        return NO;
    }
    std::lock_guard<std::mutex> lock(_managedMu);
    _managedState.finish_async_upload(wait);
    return YES;
}

- (BOOL)gmTakeManagedReadbackInto:(std::vector<gm::native::mtl::BlitCopyItem> *)outCopies
                        forceFull:(BOOL)forceFull
                      keepRecords:(BOOL)keepRecords
                      extraRanges:(const gm::native::NativeManagedBufferState::DirtyRange * _Nullable)extraRanges
                       extraCount:(uint32_t)extraCount
                        outRanges:(gm::native::NativeManagedBufferState::DirtyRange *)outRanges
                         outCount:(uint32_t *)outCount {
    std::lock_guard<std::mutex> lock(_managedMu);
    if (outCount) *outCount = 0u;
    if (!outCopies || !outRanges || !outCount || !_managedState.vram_resident ||
        _bo.gpu_va == 0ull || _vramBo.gpu_va == 0ull)
        return NO;
    uint32_t count = 0u;
    if (!_managedState.take_readback_ranges(forceFull ? true : false, extraRanges, extraCount,
                                            outRanges, gm::native::kManagedMaxDirtyRanges, count, keepRecords))
        return NO;
    for (uint32_t i = 0u; i < count; ++i) {
        gm::native::mtl::BlitCopyItem item;
        item.srcBuf = self;
        item.dstBuf = self;
        item.srcVA = _vramBo.gpu_va + outRanges[i].offset;
        item.dstVA = _bo.gpu_va + outRanges[i].offset;
        item.size = outRanges[i].length;
        item.managedCopy = gm::native::mtl::ManagedCopyKind::Readback;
        item.managedCopyLast = (i + 1u == count);
        outCopies->push_back(item);
    }
    *outCount = count;
    gm::native::mtl::NativeResProfileCounters::instance().managed_gpu_readbacks.fetch_add(
        1ull, std::memory_order_relaxed);
    return YES;
}

- (void)gmRestoreManagedReadbackRanges:(const gm::native::NativeManagedBufferState::DirtyRange *)ranges
                                 count:(uint32_t)count {
    std::lock_guard<std::mutex> lock(_managedMu);
    if (_managedState.dual_copy_enabled) {
        _managedState.restore_readback_ranges(ranges, count);
    }
}

- (BOOL)gmIsPrivate {
    return (_storageMode == MTLStorageModePrivate);
}

/* Imported from CPU pages without write permission: the GPU mapping is read-only too. */
- (BOOL)gmIsReadOnly {
    return _bo.is_read_only ? YES : NO;
}

- (BOOL)gmTryMigrateSharedForReadbackFromNonShared:(BOOL)srcIsNonShared
                                         dstOffset:(uint64_t)dstOffset
                                          copySize:(uint64_t)copySize {
    if (!_core || !srcIsNonShared) return NO;
    static const bool kIsWs = gm::native::mtl::is_current_process_window_server();
    static const char *const kEnv = std::getenv(gm::native::kSharedReadbackGttEnvVar);
    const auto eligibleLocked = [&]() -> bool {
        gm::native::SharedReadbackGttPlanInput in{
            kIsWs, static_cast<gm::native::StorageMode>(_storageMode), _bo.is_vram,
            static_cast<uint64_t>(_logicalLength), kEnv, _contentsExposed, _sharedGpuVaBound,
            _managedState.is_bda_pinned(), _parentHeap != nil, _noCopyUserPtr != nullptr,
            _cpuCacheMode == MTLCPUCacheModeWriteCombined, _hasCpuInitBytes, true, dstOffset, copySize};
        return gm::native::plan_shared_readback_gtt_migration(in);
    };
    {
        std::lock_guard<std::mutex> lock(_managedMu);
        if (!eligibleLocked()) return NO;
    }
    gm::native::NativeBuffer newBo{}, oldBo{};
    std::string err;
    bool migrated = false;
    {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (_core->runner && _core->runner->is_initialized() &&
            _core->runner->alloc_buffer(static_cast<uint64_t>(_logicalLength), false, newBo, err) &&
            !newBo.is_vram && newBo.gpu_va != 0ull && newBo.cpu != nullptr) {
            std::lock_guard<std::mutex> lock(_managedMu);
            if (eligibleLocked()) {
                if (newBo.is_stale) gm::native::clear_stale_buffer(newBo, _logicalLength, dstOffset, copySize);
                _core->runner->count_client_resource(newBo);
                oldBo = _bo;
                _bo = newBo;
                newBo = {};
                _sharedGpuVaBound = true;
                migrated = true;
                std::lock_guard<std::mutex> mapLock(_core->bufferMutex);
                if (oldBo.gpu_va != 0ull) _core->buffers.erase(oldBo.gpu_va);
                _core->buffers[_bo.gpu_va].buffer = self;
            }
        }
        if (newBo.gpu_va != 0ull && _core->runner) _core->runner->free_buffer(newBo);
        if (oldBo.gpu_va != 0ull && _core->runner) _core->runner->free_buffer(oldBo);
    }
    if (migrated) {
        _core->gl2CpuWaitEpoch.fetch_add(1ull, std::memory_order_release);
        _core->gl2ExternalDirtyGen.fetch_add(1ull, std::memory_order_release);
    }
    return migrated ? YES : NO;
}

- (nullable id)newTextureWithDescriptor:(id)descriptor
                                 offset:(NSUInteger)offset
                            bytesPerRow:(NSUInteger)bytesPerRow {
    if (!_core) {
        return nil;
    }
    gm::native::NativeBuffer viewBO{};
    {
        std::lock_guard<std::mutex> lock(_managedMu);
        _sharedGpuVaBound = true;
        _contentsExposed = true;
        viewBO = _bo;
        if (_managedState.dual_copy_enabled) {
            _managedState.pin_bda(gm::native::BdaPinSite::HeapOrAliased);
            if (_managedState.vram_resident && _vramBo.gpu_va != 0ull) {
                viewBO = _vramBo;
            }
        }
    }
    viewBO.size = static_cast<uint64_t>(_logicalLength);
    return [[GarnetNativeTexture alloc] initWithBuffer:self
                                                  core:_core
                                                device:self.device
                                            descriptor:descriptor
                                                    bo:viewBO
                                                offset:offset
                                           bytesPerRow:bytesPerRow
                                                 error:nil];
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeFunction
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeFunction {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    NSString *_name;
    NSString *_entryName;
    MTLFunctionType _functionType;
    NSData *_bitcodeData;
    uint32_t _reqdWG[3];
    uint32_t _maxTotalThreadsPerTG;
    BOOL _requiresSimdgroup32;
    MTLPatchType _patchType;
    NSInteger _patchControlPointCount;
    std::vector<gm::native::NativeFuncConstBinding> _funcConstants;
    uint64_t _funcConstantsHash;
}

- (instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                      device:(GarnetDevice *)device
                        name:(NSString *)name
                   entryName:(NSString *)entryName
                functionType:(MTLFunctionType)functionType
                 bitcodeData:(NSData *)bitcodeData
                 reqdWGSize0:(uint32_t)wg0
                 reqdWGSize1:(uint32_t)wg1
                 reqdWGSize2:(uint32_t)wg2
        maxTotalThreadsPerTG:(uint32_t)maxTG
         requiresSimdgroup32:(BOOL)reqSimd32 {
    self = [super init];
    if (!self) {
        return nil;
    }
    _core = std::move(core);
    _device = device;
    _name = [name copy];
    _entryName = [entryName copy];
    _functionType = functionType;
    _bitcodeData = [bitcodeData copy];
    gm_register_log_strings(_bitcodeData.bytes, _bitcodeData.length);
    _reqdWG[0] = wg0;
    _reqdWG[1] = wg1;
    _reqdWG[2] = wg2;
    _maxTotalThreadsPerTG = maxTG;
    _requiresSimdgroup32 = reqSimd32;
    _patchType = MTLPatchTypeNone;
    _patchControlPointCount = -1;
    return self;
}

- (NSString *)name {
    return _name;
}

- (MTLFunctionType)functionType {
    return _functionType;
}

- (MTLPatchType)patchType {
    return _patchType;
}

- (NSInteger)patchControlPointCount {
    return _patchControlPointCount;
}

- (void)gmSetSpecializedName:(NSString *)name {
    _name = [name copy];
    _gmSpecialization.specializedName = name;
}

- (void)gmSetPatchType:(MTLPatchType)patchType controlPointCount:(NSInteger)cpCount {
    _patchType = patchType;
    _patchControlPointCount = cpCount;
}

- (NSData *)gmBitcodeData {
    return _bitcodeData;
}

- (NSString *)gmEntryName {
    return _entryName;
}

- (void)gmCopyReqdWGSize:(uint32_t *)outWG {
    outWG[0] = _reqdWG[0];
    outWG[1] = _reqdWG[1];
    outWG[2] = _reqdWG[2];
}

- (uint32_t)gmMaxTotalThreadsPerTG {
    return _maxTotalThreadsPerTG;
}

- (BOOL)gmRequiresSimdgroup32 {
    return _requiresSimdgroup32;
}

- (void)gmSetFuncConstants:(const std::vector<gm::native::NativeFuncConstBinding> &)fcs
                      hash:(uint64_t)fcHash {
    _funcConstants = fcs;
    _funcConstantsHash = fcHash;
}

- (const std::vector<gm::native::NativeFuncConstBinding> &)gmFuncConstants {
    return _funcConstants;
}

- (uint64_t)gmFuncConstantsHash {
    return _funcConstantsHash;
}

- (std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)gmCore {
    return _core;
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeLibrary
 * ------------------------------------------------------------------------- */

static gm::native::mtl::Mtl4MatmulGrid mpp_grid(const nm::air::AirModule &mod,
                                                const nm::air::AirEntryPointMeta &ep) {
    nm::air::MppMatmul plan;
    if (!nm::air::match_mpp_matmul(mod, ep, plan)) return {};
    return {plan.tile_m, plan.tile_n, plan.simdgroups, plan.dtype_tag, plan.output_fp32};
}

static MTLPatchType air_patch_type_to_mtl(nm::air::AirPatchType pt) {
    switch (pt) {
    case nm::air::AirPatchType::Triangle:
        return MTLPatchTypeTriangle;
    case nm::air::AirPatchType::Quad:
        return MTLPatchTypeQuad;
    case nm::air::AirPatchType::None:
    default:
        return MTLPatchTypeNone;
    }
}

static NSInteger air_patch_cp_count(const nm::air::AirEntryPointMeta &ep) {
    /* 0 is a declared count (a patch function without control points), -1 none. */
    return ep.patch_type != nm::air::AirPatchType::None
               ? static_cast<NSInteger>(ep.patch_control_points)
               : -1;
}

@implementation GarnetNativeLibrary {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    NSData *_backingData;
    NSInteger _libraryType;
    NSString *_installName;
    NSMutableDictionary<NSString *, GarnetNativeFunction *> *_exactFunctions;
    NSMutableDictionary<NSString *, GarnetNativeFunction *> *_aliasFunctions;
    NSMutableArray<NSString *> *_functionNames;
    gm::native::mtl::LazyLibraryEntryCache<GarnetNativeFunction *> _lazyCache;
    std::mutex _libMutex;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                                 data:(NSData *)data
                                error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!data || data.length == 0) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(5, @"library data is empty");
        }
        return nil;
    }

    _core = core;
    _device = device;
    _exactFunctions = [NSMutableDictionary dictionary];
    _aliasFunctions = [NSMutableDictionary dictionary];
    _functionNames = [NSMutableArray array];

    NSData *backing = [data copy];
    _backingData = backing;
    _libraryType = 0; /* MTLLibraryTypeExecutable */
    const auto *bytes = static_cast<const uint8_t *>(backing.bytes);
    const size_t size = static_cast<size_t>(backing.length);
    const auto kind = gm::native::mtl::classify_library_data(bytes, size);

    if (kind == gm::native::mtl::LibraryContainerKind::Invalid) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                3, @"unrecognized library container (expected MTLB, FAT32, or LLVM AIR bitcode)");
        }
        return nil;
    }

    auto registerFunc = [&](GarnetNativeFunction *fn, const std::string &rawName) {
        NSString *nsRaw = [NSString stringWithUTF8String:rawName.c_str()];
        if (nsRaw && !_exactFunctions[nsRaw]) {
            _exactFunctions[nsRaw] = fn;
            [_functionNames addObject:nsRaw];
        }
        const std::string base = nm::air::extract_itanium_base_name(rawName);
        if (!base.empty() && base != rawName) {
            NSString *nsBase = [NSString stringWithUTF8String:base.c_str()];
            if (nsBase && !_aliasFunctions[nsBase]) {
                _aliasFunctions[nsBase] = fn;
            }
        }
    };

    if (kind == gm::native::mtl::LibraryContainerKind::Metallib ||
        kind == gm::native::mtl::LibraryContainerKind::FatMetallib) {
        nm::air::MtlbArchive archive;
        std::string err;
        if (!nm::air::parse_mtlb(bytes, size, true, archive, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"parse_mtlb failed: %s", err.c_str()]);
            }
            return nil;
        }
        /* Two-stage lazy .metallib load: record function table index only (0 upfront AIR parses
         * and 0 bitcode NSData copies). Individual functions parse on first newFunctionWithName:. */
        for (const auto &entry : archive.functions) {
            if (!entry.has_bitcode || !entry.bitcode_ptr || entry.bitcode_size == 0u) {
                continue;
            }
            if (entry.bitcode_ptr < bytes ||
                static_cast<size_t>(entry.bitcode_ptr - bytes) > size ||
                entry.bitcode_size > size - static_cast<size_t>(entry.bitcode_ptr - bytes)) {
                continue;
            }
            NSString *nsName = [NSString stringWithUTF8String:entry.name.c_str()];
            if (!nsName) {
                continue;
            }
            const uint64_t bcOff = static_cast<uint64_t>(entry.bitcode_ptr - bytes);
            gm::native::mtl::LazyLibraryEntryIndex idx{};
            idx.name = entry.name;
            idx.alias_name = nm::air::extract_itanium_base_name(entry.name);
            idx.bitcode_offset = bcOff;
            idx.bitcode_size = entry.bitcode_size;
            idx.mtlb_type = entry.type;
            if (entry.reflection_ptr) {
                idx.reflection_offset = static_cast<uint64_t>(entry.reflection_ptr - bytes);
                idx.reflection_size = entry.reflection_size;
            }
            if (_lazyCache.register_index(std::move(idx))) {
                [_functionNames addObject:nsName];
            }
        }
    } else if (kind == gm::native::mtl::LibraryContainerKind::SerializedLibrary) {
        std::vector<gm::native::mtl::SerializedLibraryEntry> entries;
        std::string err;
        if (!gm::native::mtl::parse_serialized_library_v1(bytes, size, entries, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"parse_serialized_library_v1 failed: %s", err.c_str()]);
            }
            return nil;
        }
        for (const auto &entry : entries) {
            NSString *nsName = [NSString stringWithUTF8String:entry.name.c_str()];
            if (!nsName) {
                continue;
            }
            gm::native::mtl::LazyLibraryEntryIndex idx{};
            idx.name = entry.name;
            idx.alias_name = nm::air::extract_itanium_base_name(entry.name);
            idx.bitcode_offset = entry.bitcode_offset;
            idx.bitcode_size = entry.bitcode_size;
            idx.mtlb_type = entry.mtlb_type;
            if (_lazyCache.register_index(std::move(idx))) {
                [_functionNames addObject:nsName];
            }
        }
    } else {
        const uint8_t *rawBc = nullptr;
        size_t rawSize = 0u;
        std::string err;
        if (!nm::air::unwrap_bitcode(bytes, size, rawBc, rawSize, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"unwrap_bitcode failed: %s", err.c_str()]);
            }
            return nil;
        }
        nm::air::AirModule mod;
        if (!nm::air::parse_air_bitcode(rawBc, rawSize, mod, err) ||
            !nm::air::parse_air_metadata(mod, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"AIR parse failed: %s", err.c_str()]);
            }
            return nil;
        }
        for (const auto &ep : mod.entries) {
            NSString *nsEntry = [NSString stringWithUTF8String:ep.func_name.c_str()];
            if (!nsEntry) {
                continue;
            }
            GarnetNativeFunction *fn =
                [[GarnetNativeFunction alloc] initWithCore:core
                                                    device:device
                                                      name:nsEntry
                                                 entryName:nsEntry
                                              functionType:gm::native::mtl::air_stage_to_mtl_type(ep.stage)
                                               bitcodeData:backing
                                               reqdWGSize0:ep.reqd_workgroup_size[0]
                                               reqdWGSize1:ep.reqd_workgroup_size[1]
                                               reqdWGSize2:ep.reqd_workgroup_size[2]
                                      maxTotalThreadsPerTG:ep.max_total_threads_per_threadgroup
                                       requiresSimdgroup32:ep.requires_simdgroup_32 ? YES : NO];
            fn.gmComputeResources = gm::native::mtl::compute_resources(mod, ep);
            fn.gmLibraryData = backing;
            fn.gmMatmulGrid = mpp_grid(mod, ep);
            [fn gmSetPatchType:air_patch_type_to_mtl(ep.patch_type)
             controlPointCount:air_patch_cp_count(ep)];
            registerFunc(fn, ep.func_name);
        }
    }

    if (_functionNames.count == 0) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                3, @"library contains no AIR functions with bitcode");
        }
        return nil;
    }
    return self;
}

- (NSArray<NSString *> *)functionNames {
    return [_functionNames copy];
}

static gm::native::NativePretranslatePool *ensure_native_pretranslate_pool(
    const std::shared_ptr<gm::native::mtl::GarnetDeviceCore> &core) {
    if (!core) return nullptr;
    std::lock_guard<std::mutex> pLock(core->pretranslateMutex);
    if (!core->pretranslateInitDone) {
        core->pretranslateInitDone = true;
        const bool isWs = gm::native::mtl::is_current_process_window_server();
        const bool isSandboxed = (std::getenv("APP_SANDBOX_CONTAINER_ID") != nullptr);
        if (gm::native::native_pretranslate_ready(
                isWs, isSandboxed, std::getenv(gm::native::kNativePretranslateEnvVar))) {
            std::weak_ptr<gm::native::mtl::GarnetDeviceCore> weakCore = core;
            auto pool = std::make_unique<gm::native::NativePretranslatePool>();
            auto workFn = [weakCore](const std::string &,
                                     const std::vector<uint8_t> &payload,
                                     std::string &outErr) -> int {
                auto lockedCore = weakCore.lock();
                if (!lockedCore) {
                    outErr = "device core destroyed";
                    return -1;
                }
                /* Never destroy the last GarnetDeviceCore ref on a NativePretranslatePool
                 * worker thread (would self-join in ~GarnetDeviceCore -> shutdown()). */
                struct DeferredCoreRelease {
                    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> ptr;
                    ~DeferredCoreRelease() {
                        if (ptr) {
                            auto moved = std::move(ptr);
                            dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                                (void)moved;
                            });
                        }
                    }
                } coreGuard{std::move(lockedCore)};
                auto &coreRef = *coreGuard.ptr;

                if (payload.size() < 56u) {
                    outErr = "invalid pretranslate payload header";
                    return -2;
                }
                uint32_t ls[3] = {1u, 1u, 1u};
                uint32_t nameLen = 0u;
                uint32_t gfxLevel = 0u;
                uint32_t abiVersion = 0u;
                std::memcpy(ls, payload.data(), 12u);
                std::memcpy(&nameLen, payload.data() + 12u, 4u);
                std::memcpy(&gfxLevel, payload.data() + 16u, 4u);
                std::memcpy(&abiVersion, payload.data() + 20u, 4u);
                gm::native::Sha256Digest cacheKey{};
                std::memcpy(cacheKey.data(), payload.data() + 24u, 32u);
                if (nameLen == 0u || 56u + nameLen >= payload.size()) {
                    outErr = "corrupt pretranslate payload bounds";
                    return -2;
                }
                std::string entryName(reinterpret_cast<const char *>(payload.data() + 56u), nameLen);
                const uint8_t *bcPtr = payload.data() + 56u + nameLen;
                const size_t bcLen = payload.size() - 56u - nameLen;

                gm::native::NativeCompiledKernel compiled{};
                gm::native::NativeShaderUploadDesc uploadDesc{};
                std::vector<uint32_t> codeDwords;
                if (!coreRef.runner || !coreRef.runner->is_initialized()) {
                    outErr = "runner unavailable for pretranslate";
                    return -3;
                }
                const std::vector<gm::native::NativeFuncConstBinding> emptyFcs;
                if (!coreRef.runner->compile_air_bitcode_fc(
                        bcPtr, bcLen, entryName, ls, false, emptyFcs, compiled, outErr,
                        false, &uploadDesc, &codeDwords, nullptr, nullptr, false, nullptr,
                        false, true, &coreRef.runnerMutex)) {
                    return -4;
                }
                if (codeDwords.empty()) {
                    outErr = "pretranslate produced empty ISA";
                    return -5;
                }
                gm::native::ba::ArchiveComputePayload cp{};
                cp.shader_config.num_sgprs = uploadDesc.num_sgprs;
                cp.shader_config.num_vgprs = uploadDesc.num_vgprs;
                cp.shader_config.num_shared_vgprs = uploadDesc.num_shared_vgprs;
                cp.shader_config.spilled_sgprs = uploadDesc.spilled_sgprs;
                cp.shader_config.spilled_vgprs = uploadDesc.spilled_vgprs;
                cp.shader_config.lds_size = uploadDesc.lds_bytes;
                cp.shader_config.float_mode = uploadDesc.float_mode;
                cp.shader_config.scratch_bytes_per_wave = uploadDesc.scratch_bytes_per_wave;
                cp.shader_config.rsrc1 = compiled.rsrc1;
                cp.shader_config.rsrc2 = compiled.rsrc2;
                cp.shader_config.rsrc3 = compiled.rsrc3;
                cp.shader_config.flags = uploadDesc.wgp_mode ? 1u : 0u;
                cp.shader_config.wave_size = uploadDesc.wave_size ? uploadDesc.wave_size : 64u;
                cp.shader_config.exec_size_bytes = uploadDesc.exec_size_bytes;
                cp.wave_size = cp.shader_config.wave_size;
                cp.num_user_sgprs = uploadDesc.num_user_sgprs ? uploadDesc.num_user_sgprs : 4u;
                cp.inline_buffer_mask = uploadDesc.inline_buffer_mask;
                cp.exec_size_bytes = uploadDesc.exec_size_bytes;
                cp.flags = (uploadDesc.uses_tg_size_sgpr ? 1u : 0u) |
                           (uploadDesc.uses_simdgroup_32 ? 2u : 0u) |
                           (uploadDesc.uses_grid_tiles ? 4u : 0u);
                cp.bindings = uploadDesc.bindings->to_words();
                cp.local_size[0] = ls[0];
                cp.local_size[1] = ls[1];
                cp.local_size[2] = ls[2];
                cp.code_dwords = std::move(codeDwords);
                cp.entry_name = uploadDesc.name.empty() ? entryName : uploadDesc.name;

                gm::native::IsaCacheEntry newEntry{};
                newEntry.key = cacheKey;
                newEntry.gfx_level = gfxLevel;
                newEntry.garnet_abi_version = abiVersion;
                newEntry.shader_config = cp.shader_config;
                gm::native::ba::encode_compute_payload(cp, newEntry.reflection_bytes);
                std::lock_guard<std::mutex> dcLock(coreRef.diskCacheMutex);
                if (auto *dc = gm::native::mtl::ensure_disk_cache_locked(coreRef, false)) {
                    (void)dc->put(newEntry, nullptr);
                }
                return 0;
            };
            if (pool->init(true, 1u, 64u, std::move(workFn))) {
                core->pretranslatePool = std::move(pool);
            }
        }
    }
    return core->pretranslatePool.get();
}

- (nullable id)newFunctionWithName:(NSString *)functionName {
    if (!functionName || functionName.length == 0) {
        return nil;
    }
    {
        std::lock_guard<std::mutex> lock(_libMutex);
        GarnetNativeFunction *fn = _exactFunctions[functionName];
        if (!fn) {
            fn = _aliasFunctions[functionName];
        }
        if (fn) {
            return fn;
        }
    }
    const char *utf8 = functionName.UTF8String;
    if (!utf8 || !_backingData) {
        return nil;
    }
    const auto *baseBytes = static_cast<const uint8_t *>(_backingData.bytes);
    const size_t totalBytes = static_cast<size_t>(_backingData.length);
    GarnetNativeFunction *resolved = nil;
    if (_lazyCache.get_or_parse(
            std::string(utf8),
            [&](const gm::native::mtl::LazyLibraryEntryIndex &idx) -> GarnetNativeFunction * {
                if (idx.bitcode_offset > totalBytes ||
                    idx.bitcode_size > totalBytes - idx.bitcode_offset) {
                    return nil;
                }
                const uint8_t *bcPtr = baseBytes + idx.bitcode_offset;
                const size_t bcLen = static_cast<size_t>(idx.bitcode_size);
                NSData *bcSlice = [_backingData subdataWithRange:NSMakeRange(
                    static_cast<NSUInteger>(idx.bitcode_offset),
                    static_cast<NSUInteger>(idx.bitcode_size))];
                uint32_t wg[3] = {0u, 0u, 0u};
                uint32_t maxTG = 0u;
                BOOL reqSimd32 = NO;
                gm::native::mtl::Mtl4MatmulGrid grid{};
                gm::native::mtl::ComputeResources resources;
                MTLFunctionType fnType =
                    static_cast<MTLFunctionType>(gm::native::mtl::map_mtlb_function_type(idx.mtlb_type));
                MTLPatchType patchType = MTLPatchTypeNone;
                NSInteger patchCPCount = -1;
                const uint8_t *rawBc = nullptr;
                size_t rawSize = 0u;
                std::string airErr;
                if (nm::air::unwrap_bitcode(bcPtr, bcLen, rawBc, rawSize, airErr)) {
                    nm::air::AirModule mod;
                    if (nm::air::parse_air_bitcode(rawBc, rawSize, mod, airErr) &&
                        nm::air::parse_air_metadata(mod, airErr)) {
                        for (const auto &ep : mod.entries) {
                            if (ep.func_name == idx.name ||
                                (!idx.alias_name.empty() &&
                                 nm::air::extract_itanium_base_name(ep.func_name) == idx.alias_name)) {
                                if (ep.func_name == idx.name) grid = mpp_grid(mod, ep);
                                resources = gm::native::mtl::compute_resources(mod, ep);
                                wg[0] = ep.reqd_workgroup_size[0];
                                wg[1] = ep.reqd_workgroup_size[1];
                                wg[2] = ep.reqd_workgroup_size[2];
                                maxTG = ep.max_total_threads_per_threadgroup;
                                reqSimd32 = ep.requires_simdgroup_32 ? YES : NO;
                                patchType = air_patch_type_to_mtl(ep.patch_type);
                                patchCPCount = air_patch_cp_count(ep);
                                if (fnType == 0) {
                                    fnType = gm::native::mtl::air_stage_to_mtl_type(ep.stage);
                                }
                                break;
                            }
                        }
                    }
                }
                NSString *nsName = [NSString stringWithUTF8String:idx.name.c_str()];
                if (!nsName) return nil;
                GarnetNativeFunction *fn =
                    [[GarnetNativeFunction alloc] initWithCore:_core
                                                        device:_device
                                                          name:nsName
                                                     entryName:nsName
                                                  functionType:fnType
                                                   bitcodeData:bcSlice
                                                   reqdWGSize0:wg[0]
                                                   reqdWGSize1:wg[1]
                                                   reqdWGSize2:wg[2]
                                          maxTotalThreadsPerTG:maxTG
                                           requiresSimdgroup32:reqSimd32];
                fn.gmComputeResources = resources;
                fn.gmLibraryData = _backingData;
                if (idx.reflection_size)
                    fn.reflectionData = [_backingData subdataWithRange:NSMakeRange(idx.reflection_offset, idx.reflection_size)];
                fn.gmMatmulGrid = grid;
                [fn gmSetPatchType:patchType controlPointCount:patchCPCount];
                if (fnType == MTLFunctionTypeKernel && wg[0] > 0u && _core) {
                    if (auto *ptPool = ensure_native_pretranslate_pool(_core)) {
                        const uint32_t ls[3] = {
                            wg[0], wg[1] ? wg[1] : 1u, wg[2] ? wg[2] : 1u
                        };
                        gm::native::ba::ArchiveEnv cacheEnv{};
                        gm::native::Sha256Digest cacheKey{};
                        if (gm::native::mtl::build_compute_disk_cache_key(
                                _core, fn, bcSlice, nsName, ls, false, false, false, false, 0u,
                                cacheEnv, cacheKey)) {
                            const uint32_t nameLen = static_cast<uint32_t>(idx.name.size());
                            std::vector<uint8_t> jobPayload;
                            jobPayload.resize(56u + nameLen + bcLen);
                            std::memcpy(jobPayload.data(), ls, 12u);
                            std::memcpy(jobPayload.data() + 12u, &nameLen, 4u);
                            std::memcpy(jobPayload.data() + 16u, &cacheEnv.gfx_level, 4u);
                            std::memcpy(jobPayload.data() + 20u, &cacheEnv.garnet_abi_version, 4u);
                            std::memcpy(jobPayload.data() + 24u, cacheKey.data(), 32u);
                            std::memcpy(jobPayload.data() + 56u, idx.name.data(), nameLen);
                            std::memcpy(jobPayload.data() + 56u + nameLen, bcPtr, bcLen);
                            (void)ptPool->enqueue(cacheKey, std::move(jobPayload));
                        }
                    }
                }
                return fn;
            },
            resolved)) {
        return resolved;
    }
    return nil;
}

- (NSData *)gmBitcodeData { return _backingData ?: [NSData data]; }
- (NSInteger)gmLibraryType { return _libraryType; }
- (nullable NSString *)gmInstallName { return _installName; }
- (void)gmSetLibraryType:(NSInteger)type { _libraryType = type; }
- (void)gmSetInstallName:(nullable NSString *)installName { _installName = [installName copy]; }

@end

/* -------------------------------------------------------------------------
 * GarnetNativeComputePipelineState
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeComputePipelineState {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    GarnetNativeFunction *_function;
    NSArray<GarnetNativeFunction *> *_linkedFunctions;
    std::vector<std::string> _linkedFunctionNames;
    std::unordered_map<std::string, std::vector<std::string>> _linkedFunctionGroups;
    std::vector<gm::native::NativeExternalLinkedTarget> _externalLinkedTargets;
    gm::native::NativeCompiledKernel _defaultKernel;
    std::mutex _cacheMutex;
    std::unordered_map<gm::native::mtl::PipelineVariantKey,
                       gm::native::NativeCompiledKernel,
                       gm::native::mtl::PipelineVariantKeyHash> _variants;
    std::unordered_map<std::string, gm::native::NativeCompiledKernel> _wmmaVariants;
    NSUInteger _maxTotalThreads;
    NSUInteger _threadExecutionWidth;
    NSUInteger _staticTGMemLen;
    BOOL _supportIcb;
    BOOL _hasFixedReqdWG;
    BOOL _hasDynamicWgKernel;
    gm::native::NativeCompiledKernel _dynamicWgKernel;
    uint32_t _defaultLocal[3];
    uint32_t _icbPsoId;
    uint64_t _icbMirrorVA;
    BOOL _icbMirrorFailed;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                             function:(GarnetNativeFunction *)function
                                error:(NSError * _Nullable * _Nullable)error {
    return [self initWithCore:std::move(core)
                       device:device
                     function:function
supportIndirectCommandBuffers:NO
                        error:error];
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                             function:(GarnetNativeFunction *)function
      supportIndirectCommandBuffers:(BOOL)supportIcb
                                error:(NSError * _Nullable * _Nullable)error {
    return [self initWithCore:std::move(core)
                       device:device
                     function:function
              linkedFunctions:nil
supportIndirectCommandBuffers:supportIcb
                        error:error];
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                             function:(GarnetNativeFunction *)function
                      linkedFunctions:(nullable NSArray<id> *)linkedFunctions
        supportIndirectCommandBuffers:(BOOL)supportIcb
                                error:(NSError * _Nullable * _Nullable)error {
    return [self initWithCore:std::move(core)
                       device:device
                     function:function
              linkedFunctions:linkedFunctions
        externalLinkedTargets:nullptr
supportIndirectCommandBuffers:supportIcb
                        error:error];
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                             function:(GarnetNativeFunction *)function
                      linkedFunctions:(nullable NSArray<id> *)linkedFunctions
              externalLinkedTargets:(const std::vector<gm::native::NativeExternalLinkedTarget> * _Nullable)externalTargets
        supportIndirectCommandBuffers:(BOOL)supportIcb
                                error:(NSError * _Nullable * _Nullable)error {
    return [self initWithCore:std::move(core)
                       device:device
                     function:function
              linkedFunctions:linkedFunctions
         linkedFunctionGroups:nullptr
        externalLinkedTargets:externalTargets
supportIndirectCommandBuffers:supportIcb
                        error:error];
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                             function:(GarnetNativeFunction *)function
                      linkedFunctions:(nullable NSArray<id> *)linkedFunctions
                 linkedFunctionGroups:(const std::unordered_map<std::string, std::vector<std::string>> * _Nullable)linkedGroups
              externalLinkedTargets:(const std::vector<gm::native::NativeExternalLinkedTarget> * _Nullable)externalTargets
        supportIndirectCommandBuffers:(BOOL)supportIcb
                                error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!core || !function || ![function isKindOfClass:[GarnetNativeFunction class]]) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"computeFunction must be a valid GarnetNativeFunction");
        }
        return nil;
    }
    if (function.functionType != MTLFunctionTypeKernel) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"computeFunction is not a compute kernel");
        }
        return nil;
    }

    if (externalTargets) {
        _externalLinkedTargets = *externalTargets;
    }
    std::unordered_set<std::string> existingExtSyms;
    for (const auto &et : _externalLinkedTargets) {
        existingExtSyms.insert(et.entry_name);
    }

    std::vector<gm::native::dynlib::CrossLibLinkedCandidate> candidates;
    std::vector<std::string> pubNames;
    NSMutableArray<GarnetNativeFunction *> *validatedLinked = [NSMutableArray array];
    NSData *entryBC = [function gmBitcodeData];
    for (id lfObj in linkedFunctions) {
        if (![lfObj isKindOfClass:[GarnetNativeFunction class]] ||
            [(GarnetNativeFunction *)lfObj device] != device) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    5, @"linked function must belong to this GarnetDevice");
            }
            return nil;
        }
        auto *lfn = static_cast<GarnetNativeFunction *>(lfObj);
        NSString *ename = [lfn gmEntryName];
        if (!ename || ename.length == 0) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(5, @"linked function missing entry name");
            }
            return nil;
        }
        NSString *lname = [lfn name];
        std::string symStr(ename.UTF8String);
        std::string linkStr = (lname && lname.length > 0) ? std::string(lname.UTF8String) : symStr;
        const bool hasAlias = (linkStr != symStr);
        NSData *lbc = [lfn gmBitcodeData];
        /* A specialized function keeps its own constants or alias name, so it links like one from another library. */
        const bool sameLib =
            entryBC && lbc && [lbc isEqualToData:entryBC] && [lfn gmFuncConstants].empty() && !hasAlias;
        if (!sameLib && (!lbc || lbc.length == 0)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    5, @"cross-library linked function missing AIR bitcode");
            }
            return nil;
        }
        gm::native::dynlib::CrossLibLinkedCandidate cand;
        cand.entry_name = std::move(symStr);
        cand.link_name = linkStr;
        cand.bitcode = (!sameLib && lbc) ? static_cast<const uint8_t *>(lbc.bytes) : nullptr;
        cand.bitcode_len = (!sameLib && lbc) ? static_cast<size_t>(lbc.length) : 0u;
        cand.same_library = sameLib;
        pubNames.push_back(std::move(linkStr));
        candidates.push_back(std::move(cand));
        [validatedLinked addObject:lfn];
    }
    std::string lerr;
    if (!candidates.empty()) {
        gm::native::dynlib::CrossLibLinkedPlan crossPlan;
        if (!gm::native::dynlib::plan_cross_library_linked_targets(candidates, crossPlan, lerr)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(5, @(lerr.c_str()));
            }
            return nil;
        }
        for (size_t idx : crossPlan.external_candidate_idxs) {
            const auto &c = candidates[idx];
            const std::string &dedupKey = c.link_name.empty() ? c.entry_name : c.link_name;
            if (!existingExtSyms.insert(dedupKey).second) {
                continue;
            }
            gm::native::NativeExternalLinkedTarget et;
            et.bitcode.assign(c.bitcode, c.bitcode + c.bitcode_len);
            et.entry_name = c.entry_name;
            et.link_name = c.link_name;
            et.func_constants = [validatedLinked[idx] gmFuncConstants];
            _externalLinkedTargets.push_back(std::move(et));
        }
    }
    if (!pubNames.empty() || (linkedGroups && !linkedGroups->empty())) {
        static const std::unordered_map<std::string, std::vector<std::string>> kEmptyGroups;
        if (!gm::native::vft::collect_linked_function_groups(
                pubNames, {}, linkedGroups ? *linkedGroups : kEmptyGroups,
                _linkedFunctionNames, _linkedFunctionGroups, lerr)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(5, @(lerr.c_str()));
            }
            return nil;
        }
    }
    _linkedFunctions = [validatedLinked copy];

    _core = std::move(core);
    _device = device;
    _function = function;
    _supportIcb = supportIcb ? YES : NO;
    _icbPsoId = UINT32_MAX;
    _icbMirrorVA = 0ull;

    uint32_t reqd[3] = {0u, 0u, 0u};
    uint32_t defLocal[3] = {64u, 1u, 1u};
    [function gmCopyReqdWGSize:reqd];
    _hasFixedReqdWG = (reqd[0] > 0u || reqd[1] > 0u || reqd[2] > 0u) ? YES : NO;
    gm::native::mtl::choose_default_local_size(reqd, defLocal);
    _defaultLocal[0] = defLocal[0];
    _defaultLocal[1] = defLocal[1];
    _defaultLocal[2] = defLocal[2];

    if (![self gmGetKernelForLocalSize:defLocal
                               partial:NO
                             outKernel:_defaultKernel
                                 error:error]) {
        return nil;
    }

    const uint32_t fnMaxTG = [function gmMaxTotalThreadsPerTG];
    _maxTotalThreads = (fnMaxTG > 0u && fnMaxTG <= gm::native::mtl::kMaxThreadsPerTG)
                           ? fnMaxTG
                           : gm::native::mtl::kMaxThreadsPerTG;
    _threadExecutionWidth = _defaultKernel.wave_size ? _defaultKernel.wave_size : 64u;
    _staticTGMemLen = _defaultKernel.lds_bytes;
    _label = [function.name copy];
    return self;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                             function:(GarnetNativeFunction *)function
        supportIndirectCommandBuffers:(BOOL)supportIcb
                       archivePayload:(const gm::native::ba::ArchiveComputePayload &)payload
                                error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!core || !function || ![function isKindOfClass:[GarnetNativeFunction class]] ||
        function.functionType != MTLFunctionTypeKernel || payload.code_dwords.empty()) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"invalid compute archive payload or function");
        }
        return nil;
    }

    _core = std::move(core);
    _device = device;
    _function = function;
    _supportIcb = supportIcb ? YES : NO;
    _icbPsoId = UINT32_MAX;
    _icbMirrorVA = 0ull;
    _defaultLocal[0] = payload.local_size[0] ? payload.local_size[0] : 64u;
    _defaultLocal[1] = payload.local_size[1] ? payload.local_size[1] : 1u;
    _defaultLocal[2] = payload.local_size[2] ? payload.local_size[2] : 1u;

    gm::native::NativeShaderUploadDesc up{};
    up.name = payload.entry_name.empty() ? std::string(function.name.UTF8String ?: "") : payload.entry_name;
    up.code = payload.code_dwords.data();
    up.code_dwords = payload.code_dwords.size();
    up.exec_size_bytes = payload.exec_size_bytes;
    up.wave_size = payload.wave_size ? payload.wave_size : 64u;
    up.num_vgprs = std::max<uint32_t>(payload.shader_config.num_vgprs, 1u);
    up.num_sgprs = payload.shader_config.num_sgprs;
    up.num_shared_vgprs = payload.shader_config.num_shared_vgprs;
    up.spilled_vgprs = payload.shader_config.spilled_vgprs;
    up.spilled_sgprs = payload.shader_config.spilled_sgprs;
    up.float_mode = payload.shader_config.float_mode;
    up.lds_bytes = payload.shader_config.lds_size;
    up.scratch_bytes_per_wave = payload.shader_config.scratch_bytes_per_wave;
    up.wgp_mode = (payload.shader_config.flags & 1u) != 0u;
    up.num_user_sgprs = payload.num_user_sgprs ? payload.num_user_sgprs : 4u;
    up.inline_buffer_mask = payload.inline_buffer_mask;
    up.uses_tg_size_sgpr = (payload.flags & 1u) != 0u;
    up.uses_simdgroup_32 = (payload.flags & 2u) != 0u;
    up.uses_grid_tiles = (payload.flags & 4u) != 0u;
    up.bindings = gm::native::mtl::unpack_bindings(payload);
    if (!up.bindings) {
        if (error) *error = gm::native::mtl::make_native_objc_error(5, @"invalid compute archive bindings");
        return nil;
    }

    std::string uerr;
    {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (!_core->runner || !_core->runner->is_initialized()) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(2, @"compute runner not initialized");
            }
            return nil;
        }
        if (!_core->runner->upload_compiled_shader(up, _defaultKernel, uerr)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"archive compute ISA upload failed: %s", uerr.c_str()]);
            }
            return nil;
        }
    }
    {
        NSString *archEntry = [function gmEntryName];
        const bool isMpsConv2d =
            gm::native::native_ai_wmma_is_mps_conv2d_name(std::string(archEntry.UTF8String ?: "")) ||
            gm::native::native_ai_wmma_is_mps_conv2d_name(std::string(function.name.UTF8String ?: "")) ||
            gm::native::native_ai_wmma_is_mps_conv2d_name(up.name);
        if (isMpsConv2d) {
            NSData *bc = [function gmBitcodeData];
            gm::native::ba::ArchiveEnv archEnv{};
            gm::native::Sha256Digest archKey{};
            const bool hasArchKey = bc && bc.length > 0 && archEntry && archEntry.length > 0 &&
                gm::native::mtl::build_compute_disk_cache_key(
                    _core, function, bc, archEntry, _defaultLocal, (payload.flags & 16u) != 0u,
                    false, supportIcb ? true : false, false, 0u, archEnv, archKey);
            std::lock_guard<std::mutex> runLock(_core->runnerMutex);
            auto pit = hasArchKey ? _core->mpsConv2dProofCache.find(archKey) : _core->mpsConv2dProofCache.end();
            if (pit != _core->mpsConv2dProofCache.end()) {
                _defaultKernel.mps_conv2d = pit->second;
            } else if (bc && bc.length > 0 && archEntry && archEntry.length > 0 &&
                       _core->runner && _core->runner->is_initialized()) {
                gm::native::NativeCompiledKernel proved{};
                std::string perr;
                if (_core->runner->compile_air_bitcode_fc(
                        static_cast<const uint8_t *>(bc.bytes), static_cast<size_t>(bc.length),
                        std::string(archEntry.UTF8String), _defaultLocal, (payload.flags & 16u) != 0u,
                        [function gmFuncConstants], proved, perr)) {
                    _defaultKernel.mps_conv2d = proved.mps_conv2d;
                    if (hasArchKey) _core->mpsConv2dProofCache[archKey] = proved.mps_conv2d;
                }
            }
        }
    }
    const gm::native::mtl::PipelineVariantKey defKey{_defaultLocal[0], _defaultLocal[1], _defaultLocal[2],
                                                     (payload.flags & 16u) != 0u};
    _variants.emplace(defKey, _defaultKernel);

    const uint32_t fnMaxTG = [function gmMaxTotalThreadsPerTG];
    _maxTotalThreads = (fnMaxTG > 0u && fnMaxTG <= gm::native::mtl::kMaxThreadsPerTG)
                           ? fnMaxTG
                           : gm::native::mtl::kMaxThreadsPerTG;
    _threadExecutionWidth = _defaultKernel.wave_size ? _defaultKernel.wave_size : 64u;
    _staticTGMemLen = _defaultKernel.lds_bytes;
    _label = [function.name copy];
    return self;
}

- (uint64_t)gmEnsureIcbMirrorGpuVA {
    return _supportIcb ? [self gmCompileIcbMirror] : 0ull;
}

- (uint64_t)gmEnsureDispatchMirrorGpuVA {
    /* The mirror is compiled without linked functions. */
    if (_linkedFunctions.count != 0u || !_linkedFunctionNames.empty() || !_linkedFunctionGroups.empty())
        return 0ull;
    return [self gmCompileIcbMirror];
}

- (uint64_t)gmCompileIcbMirror {
    if (!_core || !_function) return 0ull;
    const auto &resources = _function.gmComputeResources;
    if (!resources.icbStageTableSupported() ||
        (_defaultKernel.bindings && _defaultKernel.bindings->imageblock_stride != 0u)) {
        /* Tensor bindings, resource layouts the compiler does not support, and imageblocks,
         * whose size and base the expander does not pass to the kernel. */
        return 0ull;
    }
    std::lock_guard<std::mutex> cacheLock(_cacheMutex);
    if (_icbMirrorVA != 0ull || _icbMirrorFailed) return _icbMirrorVA;
    if (!_core->runner || !_core->runner->is_initialized()) return 0ull;
    std::unique_lock<std::mutex> runLock(_core->runnerMutex);
    if (_core->icbPsoTableBO.gpu_va == 0ull) {
        gm::native::NativeBuffer bo{};
        std::string err;
        const uint64_t bytes = static_cast<uint64_t>(gm::native::kNativeIcbMaxPsoCount) *
                               sizeof(gm::native::NativeIcbComputePsoMirror);
        if (!_core->runner->alloc_buffer(bytes, false, bo, err) || !bo.cpu) return 0ull;
        std::memset(bo.cpu, 0, static_cast<size_t>(bytes));
        _core->icbPsoTableBO = bo;
    }
    NSData *bc = [_function gmBitcodeData];
    NSString *entry = [_function gmEntryName];
    if (!bc || bc.length == 0 || !entry || entry.length == 0) return 0ull;
    runLock.unlock();
    gm::native::NativeCompiledKernel icbKernel;
    std::string icbErr;
    if (!_core->runner->compile_air_bitcode_fc(
            static_cast<const uint8_t *>(bc.bytes),
            static_cast<size_t>(bc.length),
            std::string(entry.UTF8String),
            nullptr, false, [_function gmFuncConstants], icbKernel, icbErr,
            /*dynamic_workgroup_size=*/true, nullptr, nullptr, nullptr, nullptr, false, nullptr,
            false, true, &_core->runnerMutex)) {
        _icbMirrorFailed = YES;
        return 0ull;
    }
    runLock.lock();
    if (_core->icbPsoCount >= gm::native::kNativeIcbMaxPsoCount) return 0ull;
    const uint32_t id = _core->icbPsoCount++;
    _core->icbPsoBindings.resize(_core->icbPsoCount);
    _core->icbPsoBindings[id] = _defaultKernel.bindings;
    gm::native::NativeIcbComputePsoMirror mirror{};
    mirror.code_va = icbKernel.code_va;
    mirror.rsrc1 = icbKernel.rsrc1;
    mirror.rsrc2 = icbKernel.rsrc2;
    mirror.rsrc3 = icbKernel.rsrc3;
    mirror.compute_resource_limits = 0u; /* Derived dynamically per slot by expander. */
    mirror.wave_size = icbKernel.wave_size ? icbKernel.wave_size : 64u;
    mirror.num_user_sgprs =
        icbKernel.num_user_sgprs ? icbKernel.num_user_sgprs : 4u;
    const uint32_t static_lds_blocks = (icbKernel.rsrc2 >> 15u) & 0x1FFu;
    if (static_lds_blocks > GM_NATIVE_GFX12_MAX_LDS_BLOCKS) return 0ull;
    mirror.inline_buffer_mask = icbKernel.inline_buffer_mask;
    mirror.max_lds_bytes = (GM_NATIVE_GFX12_MAX_LDS_BLOCKS - static_lds_blocks) * 512u;
    mirror.default_threads[0] = _defaultLocal[0] ? _defaultLocal[0] : 64u;
    mirror.default_threads[1] = _defaultLocal[1] ? _defaultLocal[1] : 1u;
    mirror.default_threads[2] = _defaultLocal[2] ? _defaultLocal[2] : 1u;
    mirror.flags = gm::native::NATIVE_ICB_PSO_FLAG_VALID |
                   (static_cast<uint32_t>(_maxTotalThreads) << gm::native::kNativeIcbPsoMaxThreadsShift);
    mirror.elf_e_flags = GM_NATIVE_EF_AMDGPU_MACH_GFX1201;
    mirror.reserved0 = id;
    auto *dst = static_cast<uint8_t *>(_core->icbPsoTableBO.cpu) +
                static_cast<uint64_t>(id) * sizeof(mirror);
    std::memcpy(dst, &mirror, sizeof(mirror));
    std::atomic_thread_fence(std::memory_order_release);
    _icbPsoId = id;
    _icbMirrorVA = _core->icbPsoTableBO.gpu_va +
                   static_cast<uint64_t>(id) * sizeof(mirror);
    if (icbKernel.scratch_bytes_per_wave > _core->icbMaxScratchBytesPerWave) {
        _core->icbMaxScratchBytesPerWave = icbKernel.scratch_bytes_per_wave;
    }
    return _icbMirrorVA;
}

- (const uint32_t *)gmDefaultThreadgroupSize { return _defaultLocal; }
- (uint32_t)gmIcbPsoId {
    return _icbPsoId;
}

- (BOOL)gmGetKernelForLocalSize:(const uint32_t *)localSize
                        partial:(BOOL)partial
                      outKernel:(gm::native::NativeCompiledKernel &)outKernel
                          error:(NSError * _Nullable * _Nullable)error {
    return [self gmGetKernelForLocalSize:localSize
                                 partial:partial
                       foldedIndirectGrid:NO
                              outKernel:outKernel
                                  error:error];
}

- (BOOL)gmGetKernelForLocalSize:(const uint32_t *)localSize
                        partial:(BOOL)partial
              foldedIndirectGrid:(BOOL)folded
                       outKernel:(gm::native::NativeCompiledKernel &)outKernel
                           error:(NSError * _Nullable * _Nullable)error {
    const gm::native::mtl::PipelineVariantKey key{localSize[0], localSize[1], localSize[2], bool(partial), bool(folded)};
    /* Lock order: _cacheMutex -> _core->runnerMutex. */
    std::lock_guard<std::mutex> cacheLock(_cacheMutex);
    auto it = _variants.find(key);
    if (it == _variants.end() && partial && !folded) { /* a large kernel has one variant for all grids */
        it = _variants.find({localSize[0], localSize[1], localSize[2], false, false});
        if (it != _variants.end() && !(it->second.bindings && it->second.bindings->serves_any_grid)) it = _variants.end();
    }
    if (it != _variants.end()) {
        outKernel = it->second;
        return YES;
    }

    const bool isDefaultLocal =
        (localSize[0] == _defaultLocal[0] &&
         localSize[1] == _defaultLocal[1] &&
         localSize[2] == _defaultLocal[2]);
    static const bool kWgSpecEnabled =
        gm::native::mtl::native_wg_specialize_enabled(std::getenv("GARNET_NATIVE_WG_SPECIALIZE"));
    const auto wgAction = gm::native::mtl::plan_wg_specialize_action(
        kWgSpecEnabled, _hasFixedReqdWG ? true : false, partial ? true : false,
        isDefaultLocal, _variants.size());

    static const bool kIsWs = gm::native::mtl::is_current_process_window_server();
    static const bool kRtSidecar =
        gm::native::rt::native_rt_curves_ready(kIsWs, std::getenv("GARNET_RT_CURVES"), true) ||
        gm::native::rt::native_rt_motion_ready(kIsWs, std::getenv("GARNET_RT_MOTION"), true);
    static const bool kDiskCacheEnvReady =
        gm::native::native_disk_cache_ready(kIsWs, std::getenv("GARNET_NATIVE_DISK_CACHE"));

    if (wgAction == gm::native::mtl::WgSpecializeAction::UseDynamicFallback && !folded) {
        if (_hasDynamicWgKernel) {
            outKernel = _dynamicWgKernel;
            return YES;
        }
        NSData *bc = [_function gmBitcodeData];
        NSString *entry = [_function gmEntryName];
        if (bc && bc.length > 0 && entry && entry.length > 0) {
            gm::native::NativeCompiledKernel dynCompiled{};
            std::string derr;
            if (_core->runner && _core->runner->is_initialized() &&
                _core->runner->compile_air_bitcode_fc(
                    static_cast<const uint8_t *>(bc.bytes),
                    static_cast<size_t>(bc.length),
                    std::string(entry.UTF8String),
                    _defaultLocal,
                    false,
                    [_function gmFuncConstants],
                    dynCompiled,
                    derr,
                    /*dynamic_workgroup_size=*/true,
                    nullptr, nullptr,
                    _linkedFunctionNames.empty() ? nullptr : &_linkedFunctionNames,
                    _externalLinkedTargets.empty() ? nullptr : &_externalLinkedTargets,
                    kRtSidecar,
                    _linkedFunctionGroups.empty() ? nullptr : &_linkedFunctionGroups,
                    false, true, &_core->runnerMutex)) {
                _dynamicWgKernel = dynCompiled;
                _hasDynamicWgKernel = YES;
                outKernel = _dynamicWgKernel;
                return YES;
            }
        }
        /* If dynamic-WG compile is unavailable, fall through to exact-variant compile. */
    }

    NSData *bc = [_function gmBitcodeData];
    NSString *entry = [_function gmEntryName];
    if (!bc || bc.length == 0 || !entry || entry.length == 0) {
        if (error) *error = gm::native::mtl::make_native_objc_error(3, @"function missing AIR bitcode");
        return NO;
    }
    gm::native::NativeCompiledKernel compiled;
    std::string err;
    const uint32_t ls[3] = {localSize[0], localSize[1], localSize[2]};
    const bool isWs = kIsWs;
    const bool rtSidecar = kRtSidecar;
    const bool canUseCacheKey = true;
    const bool canUseDiskCache = kDiskCacheEnvReady && canUseCacheKey;
    gm::native::ba::ArchiveEnv cacheEnv{};
    gm::native::Sha256Digest cacheKey{};
    bool haveCacheKey = false;
    bool cacheHit = false;

    /* Folded variants have a distinct ABI (load_workgroup_id is reconstructed
     * from the +416 grid record), so never hydrate them from an ordinary
     * archive payload whose metadata predates that lowering. */
    if (canUseCacheKey && !folded) {
        const bool threadGroupSizeIsMultiple =
            [_function respondsToSelector:@selector(threadGroupSizeIsMultipleOfThreadExecutionWidth)]
                ? ((BOOL (*)(id, SEL))objc_msgSend)(
                      _function, @selector(threadGroupSizeIsMultipleOfThreadExecutionWidth))
                : NO;
        const uint64_t maxCallStackDepth =
            [_function respondsToSelector:@selector(maxCallStackDepth)]
                ? static_cast<uint64_t>(((NSUInteger (*)(id, SEL))objc_msgSend)(
                      _function, @selector(maxCallStackDepth)))
                : 0u;
        haveCacheKey = gm::native::mtl::build_compute_disk_cache_key(
            _core, _function, bc, entry, ls, partial ? true : false, rtSidecar,
            _supportIcb ? true : false, threadGroupSizeIsMultiple ? true : false,
            maxCallStackDepth, cacheEnv, cacheKey,
            _linkedFunctionNames.empty() ? nullptr : &_linkedFunctionNames,
            _linkedFunctionGroups.empty() ? nullptr : &_linkedFunctionGroups,
            _externalLinkedTargets.empty() ? nullptr : &_externalLinkedTargets);
    }
    if (haveCacheKey) {
        auto tryUploadPayload = [&](const uint8_t *metaBytes, size_t metaLen) -> bool {
            gm::native::ba::ArchiveComputePayload payload{};
            if (!gm::native::ba::decode_compute_payload(metaBytes, metaLen, payload) ||
                payload.code_dwords.empty()) {
                return false;
            }
            gm::native::NativeShaderUploadDesc up{};
            up.name = payload.entry_name.empty() ? std::string(entry.UTF8String) : payload.entry_name;
            up.code = payload.code_dwords.data();
            up.code_dwords = payload.code_dwords.size();
            up.exec_size_bytes = payload.exec_size_bytes;
            up.wave_size = payload.wave_size ? payload.wave_size : 64u;
            up.num_vgprs = std::max<uint32_t>(payload.shader_config.num_vgprs, 1u);
            up.num_sgprs = payload.shader_config.num_sgprs;
            up.num_shared_vgprs = payload.shader_config.num_shared_vgprs;
            up.spilled_vgprs = payload.shader_config.spilled_vgprs;
            up.spilled_sgprs = payload.shader_config.spilled_sgprs;
            up.float_mode = payload.shader_config.float_mode;
            up.lds_bytes = payload.shader_config.lds_size;
            up.scratch_bytes_per_wave = payload.shader_config.scratch_bytes_per_wave;
            up.wgp_mode = (payload.shader_config.flags & 1u) != 0u;
            up.num_user_sgprs = payload.num_user_sgprs ? payload.num_user_sgprs : 4u;
            up.inline_buffer_mask = payload.inline_buffer_mask;
            up.uses_tg_size_sgpr = (payload.flags & 1u) != 0u;
            up.uses_simdgroup_32 = (payload.flags & 2u) != 0u;
            up.uses_grid_tiles = (payload.flags & 4u) != 0u;
            up.bindings = gm::native::mtl::unpack_bindings(payload);
            if (!up.bindings) return false;
            std::string uerr;
            std::lock_guard<std::mutex> runLock(_core->runnerMutex);
            if (_core->runner && _core->runner->is_initialized() &&
                _core->runner->upload_compiled_shader(up, compiled, uerr)) {
                compiled.is_partial_variant = partial ? true : false;
                return true;
            }
            return false;
        };

        /* Lookup order: (0) in-memory bounded PSO LRU cache, (1) read-only NMAIRPK1 pack,
         * (2) writable GRBA v3 disk cache, (3) live AIR->NIR->ACO compile. */
        const bool isMpsConv2d =
            gm::native::native_ai_wmma_is_mps_conv2d_name(std::string(entry.UTF8String ?: "")) ||
            gm::native::native_ai_wmma_is_mps_conv2d_name(std::string(_function.name.UTF8String ?: ""));
        std::vector<uint8_t> memBlob;
        if (_core->inMemComputePsoCache.get(cacheKey, memBlob) && !memBlob.empty()) {
            cacheHit = tryUploadPayload(memBlob.data(), memBlob.size());
        }
        gm::native::Nmairpk1FunctionRecord packRec{};
        if (!cacheHit &&
            gm::native::mtl::lookup_shader_pack_entry(
                _core, std::string(entry.UTF8String), cacheKey,
                gm::native::Nmairpk1Stage::Compute, packRec) &&
            !packRec.meta_bytes.empty()) {
            cacheHit = tryUploadPayload(packRec.meta_bytes.data(), packRec.meta_bytes.size());
            if (cacheHit) _core->inMemComputePsoCache.put(cacheKey, packRec.meta_bytes);
        }
        if (!cacheHit && canUseDiskCache) {
            gm::native::IsaCacheEntry cachedEntry{};
            gm::native::CacheStatus gst = gm::native::CacheStatus::Miss;
            {
                std::lock_guard<std::mutex> dcLock(_core->diskCacheMutex);
                if (auto *dc = gm::native::mtl::ensure_disk_cache_locked(*_core, isWs)) {
                    gst = dc->get(cacheKey, cachedEntry, /*invalidate_legacy=*/true);
                }
            }
            if (gst == gm::native::CacheStatus::Ok) {
                cacheHit = tryUploadPayload(cachedEntry.reflection_bytes.data(),
                                            cachedEntry.reflection_bytes.size());
                if (cacheHit) _core->inMemComputePsoCache.put(cacheKey, cachedEntry.reflection_bytes);
            }
        }
        if (!cacheHit) {
            gm::native::IsaCacheEntry prewarmEntry{};
            if (gm::native::mtl::lookup_prewarm_pso_entry(_core, cacheKey, prewarmEntry)) {
                cacheHit = tryUploadPayload(prewarmEntry.reflection_bytes.data(),
                                            prewarmEntry.reflection_bytes.size());
                if (cacheHit) _core->inMemComputePsoCache.put(cacheKey, prewarmEntry.reflection_bytes);
            }
        }
        if (cacheHit && isMpsConv2d) {
            std::lock_guard<std::mutex> runLock(_core->runnerMutex);
            auto pit = _core->mpsConv2dProofCache.find(cacheKey);
            if (pit != _core->mpsConv2dProofCache.end()) {
                compiled.mps_conv2d = pit->second;
            } else {
                cacheHit = false; /* Prove once via AIR->NIR on first hit in this process. */
            }
        }
    }

    if (!cacheHit) {
        gm::native::NativePretranslatePool *ptPool = ensure_native_pretranslate_pool(_core);
        gm::native::NativePretranslatePool::ScopedForegroundPreempt fgPreempt(ptPool);
        gm::native::NativeShaderUploadDesc uploadDesc{};
        std::vector<uint32_t> codeDwords;
        {
            if (!_core->runner || !_core->runner->is_initialized()) {
                if (error) {
                    *error = gm::native::mtl::make_native_objc_error(2, @"compute runner not initialized");
                }
                return NO;
            }
            const auto &fcs = [_function gmFuncConstants];
            if (!_core->runner->compile_air_bitcode_fc(
                    static_cast<const uint8_t *>(bc.bytes),
                    static_cast<size_t>(bc.length),
                    std::string(entry.UTF8String),
                    ls,
                    partial ? true : false,
                    fcs,
                    compiled,
                    err,
                    false,
                    haveCacheKey ? &uploadDesc : nullptr,
                    haveCacheKey ? &codeDwords : nullptr,
                    _linkedFunctionNames.empty() ? nullptr : &_linkedFunctionNames,
                    _externalLinkedTargets.empty() ? nullptr : &_externalLinkedTargets,
                    rtSidecar,
                    _linkedFunctionGroups.empty() ? nullptr : &_linkedFunctionGroups,
                    folded ? true : false, true, &_core->runnerMutex)) {
                if (error) {
                    *error = gm::native::mtl::make_native_objc_error(
                        3, [NSString stringWithFormat:@"AIR->NIR->ACO compile failed: %s", err.c_str()]);
                }
                return NO;
            }
            if (haveCacheKey &&
                (gm::native::native_ai_wmma_is_mps_conv2d_name(std::string(entry.UTF8String ?: "")) ||
                 gm::native::native_ai_wmma_is_mps_conv2d_name(std::string(_function.name.UTF8String ?: "")))) {
                std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                _core->mpsConv2dProofCache[cacheKey] = compiled.mps_conv2d;
            }
        }
        if (haveCacheKey && !codeDwords.empty()) {
            gm::native::ba::ArchiveComputePayload payload{};
            payload.shader_config.num_sgprs = uploadDesc.num_sgprs;
            payload.shader_config.num_vgprs = uploadDesc.num_vgprs;
            payload.shader_config.num_shared_vgprs = uploadDesc.num_shared_vgprs;
            payload.shader_config.spilled_sgprs = uploadDesc.spilled_sgprs;
            payload.shader_config.spilled_vgprs = uploadDesc.spilled_vgprs;
            payload.shader_config.lds_size = uploadDesc.lds_bytes;
            payload.shader_config.float_mode = uploadDesc.float_mode;
            payload.shader_config.scratch_bytes_per_wave = uploadDesc.scratch_bytes_per_wave;
            payload.shader_config.rsrc1 = compiled.rsrc1;
            payload.shader_config.rsrc2 = compiled.rsrc2;
            payload.shader_config.rsrc3 = compiled.rsrc3;
            payload.shader_config.flags = uploadDesc.wgp_mode ? 1u : 0u;
            payload.shader_config.wave_size = uploadDesc.wave_size ? uploadDesc.wave_size : 64u;
            payload.shader_config.exec_size_bytes = uploadDesc.exec_size_bytes;
            payload.wave_size = uploadDesc.wave_size ? uploadDesc.wave_size : 64u;
            payload.num_user_sgprs = uploadDesc.num_user_sgprs ? uploadDesc.num_user_sgprs : 4u;
            payload.inline_buffer_mask = uploadDesc.inline_buffer_mask;
            payload.exec_size_bytes = uploadDesc.exec_size_bytes;
            payload.flags = (uploadDesc.uses_tg_size_sgpr ? 1u : 0u) |
                            (uploadDesc.uses_simdgroup_32 ? 2u : 0u) |
                            (uploadDesc.uses_grid_tiles ? 4u : 0u) |
                            (partial ? 16u : 0u);
            payload.bindings = uploadDesc.bindings->to_words();
            payload.local_size[0] = ls[0];
            payload.local_size[1] = ls[1];
            payload.local_size[2] = ls[2];
            payload.code_dwords = std::move(codeDwords);
            payload.entry_name = uploadDesc.name;

            gm::native::IsaCacheEntry newEntry{};
            newEntry.key = cacheKey;
            newEntry.gfx_level = cacheEnv.gfx_level;
            newEntry.garnet_abi_version = cacheEnv.garnet_abi_version;
            newEntry.shader_config = payload.shader_config;
            gm::native::ba::encode_compute_payload(payload, newEntry.reflection_bytes);
            _core->inMemComputePsoCache.put(cacheKey, newEntry.reflection_bytes);
            if (canUseDiskCache) {
                std::lock_guard<std::mutex> dcLock(_core->diskCacheMutex);
                if (auto *dc = gm::native::mtl::ensure_disk_cache_locked(*_core, isWs)) {
                    (void)dc->put(newEntry, nullptr);
                }
            }
            gm::native::mtl::store_prewarm_pso_entry(_core, newEntry);
        }
    }

    _variants.emplace(key, compiled);
    outKernel = std::move(compiled);
    return YES;
}

- (BOOL)gmGetMlxWmmaKernelWithDesc:(const gm::native::NativeMlxWmmaCompileDesc &)desc
                         outKernel:(gm::native::NativeCompiledKernel &)outKernel
                             error:(NSError * _Nullable * _Nullable)error {
    std::string key = desc.is_mps_conv2d
                          ? (desc.name + "|conv2d|" + (desc.mps_split_bf16 ? "S" : "B") +
                             "|p" + std::to_string(desc.mps_conv_path) +
                             "|e" + std::to_string(desc.mps_epilogue))
                          : (desc.name + "|" + std::to_string(desc.dtype_tag) +
                             (desc.trans_a ? "T" : "N") + (desc.trans_b ? "T" : "N") +
                             (desc.aligned_64x64x32 ? "A" : "G") + (desc.tile_128x128 ? "W" : "S") +
                             (desc.output_fp32 ? "F32" : "F16"));
    std::lock_guard<std::mutex> cacheLock(_cacheMutex);
    auto it = _wmmaVariants.find(key);
    if (it != _wmmaVariants.end()) {
        outKernel = it->second;
        return YES;
    }

    gm::native::NativeCompiledKernel compiled;
    std::string err;
    {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (!_core->runner || !_core->runner->is_initialized()) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(2, @"compute runner not initialized");
            }
            return NO;
        }
        if (!_core->runner->compile_mlx_gemm_wmma_kernel(desc, compiled, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"MLX WMMA compile failed: %s", err.c_str()]);
            }
            return NO;
        }
    }
    _wmmaVariants.emplace(key, compiled);
    outKernel = std::move(compiled);
    return YES;
}

- (const std::shared_ptr<const gm::native::NativeKernelBindings> &)gmBindings {
    return _defaultKernel.bindings;
}

- (GarnetNativeFunction *)gmFunction {
    return _function;
}

- (void)gmLimitTotalThreads:(NSUInteger)limit {
    if (limit) _maxTotalThreads = std::min(_maxTotalThreads, limit);
}

- (nullable id)functionHandleWithFunction:(id)function {
    if (![function isKindOfClass:[GarnetNativeFunction class]]) {
        return nil;
    }
    auto *fn = static_cast<GarnetNativeFunction *>(function);
    NSString *wantEntry = [fn gmEntryName];
    NSString *wantName = [fn name];
    if ((!wantEntry || wantEntry.length == 0) && (!wantName || wantName.length == 0)) {
        return nil;
    }
    const std::string wantE = (wantEntry && wantEntry.length > 0) ? std::string(wantEntry.UTF8String) : std::string();
    const std::string wantN = (wantName && wantName.length > 0) ? std::string(wantName.UTF8String) : std::string();
    for (uint32_t i = 0u; i < static_cast<uint32_t>(_linkedFunctionNames.size()); ++i) {
        if ((!wantN.empty() && _linkedFunctionNames[i] == wantN) ||
            (!wantE.empty() && _linkedFunctionNames[i] == wantE)) {
            return [[GarnetNativeFunctionHandle alloc] initWithDevice:_device
                                                                 name:fn.name ?: wantEntry
                                                         functionType:fn.functionType
                                                          targetIndex:i
                                                           ownerToken:(__bridge const void *)self];
        }
    }
    return nil;
}

- (nullable id)functionHandleWithName:(NSString *)name {
    const std::string want(name.UTF8String ?: "");
    const auto it = std::find_if(_linkedFunctionNames.begin(), _linkedFunctionNames.end(), [&](const std::string &n) {
        return n == want || nm::air::extract_itanium_base_name(n) == want; /* visible functions are mangled */
    });
    if (!name.length || it == _linkedFunctionNames.end()) return nil;
    return [[GarnetNativeFunctionHandle alloc] initWithDevice:_device
                                                         name:name
                                                 functionType:MTLFunctionTypeVisible
                                                  targetIndex:static_cast<uint32_t>(it - _linkedFunctionNames.begin())
                                                   ownerToken:(__bridge const void *)self];
}

- (nullable id)newVisibleFunctionTableWithDescriptor:(id)descriptor {
    if (!descriptor || ![descriptor respondsToSelector:@selector(functionCount)]) {
        return nil;
    }
    const NSUInteger cnt = ((NSUInteger (*)(id, SEL))objc_msgSend)(
        descriptor, @selector(functionCount));
    GarnetNativeVisibleFunctionTable *table = [[GarnetNativeVisibleFunctionTable alloc]
        initWithCore:_core
              device:_device
       functionCount:cnt
         targetCount:static_cast<uint32_t>(_linkedFunctionNames.size())
          ownerToken:(__bridge const void *)self
               error:nil];
    [table gmSetTargetNames:_linkedFunctionNames];
    return table;
}

- (nullable id)newIntersectionFunctionTableWithDescriptor:(id)descriptor {
    if (!descriptor || ![descriptor respondsToSelector:@selector(functionCount)]) {
        return nil;
    }
    const NSUInteger cnt = ((NSUInteger (*)(id, SEL))objc_msgSend)(
        descriptor, @selector(functionCount));
    return [[GarnetNativeIntersectionFunctionTable alloc]
        initWithCore:_core
              device:_device
       functionCount:cnt
         targetCount:static_cast<uint32_t>(_linkedFunctionNames.size())
          ownerToken:(__bridge const void *)self
               error:nil];
}

- (BOOL)gmChecksAddresses { return NO; }

- (BOOL)gmMatchesMlxWmma:(gm::native::NativeWmmaKernelMatch &)outMatch {
    outMatch = {};
    if (!_function) return NO;
    std::string fnName = [_function gmEntryName].UTF8String ?: "";
    const std::string base = nm::air::extract_itanium_base_name(fnName);
    if (!base.empty()) fnName = base;

    gm::native::NativeWmmaFcFlags fcFlags{};
    const auto &fcs = [_function gmFuncConstants];
    if (!fcs.empty()) {
        fcFlags.has_explicit_fcs = true;
        for (const auto &fc : fcs) {
            bool bval = false;
            if (fc.size > 0u) bval = (fc.data[0] != 0u);
            if (fc.index == 10u) fcFlags.has_batch = bval;
            if (fc.index == 100u) fcFlags.use_out_source = bval;
            if (fc.index == 110u) fcFlags.do_axpby = bval;
        }
    }
    /* Slot mask is verified dynamically against encoder bindings during dispatch. */
    gm::native::NativeAirBufferSlotSummary slots{};
    slots.buffer_slot_mask = (1u << 0u) | (1u << 1u) | (1u << 3u) | (1u << 4u);
    if (gm::native::native_ai_wmma_match_mlx(fnName, fcFlags, slots, outMatch))
        return YES;
    slots.buffer_slot_mask = 0x1fu;
    return gm::native::native_ai_wmma_match_mps_gemm(fnName, slots, outMatch) ? YES : NO;
}

- (BOOL)gmGetMpsConv2dProof:(gm::native::NativeMpsConv2dProof &)outProof {
    outProof = _defaultKernel.mps_conv2d;
    return outProof.eligible ? YES : NO;
}

- (NSUInteger)maxTotalThreadsPerThreadgroup {
    return _maxTotalThreads;
}

- (NSUInteger)threadExecutionWidth {
    return _threadExecutionWidth;
}

- (NSUInteger)staticThreadgroupMemoryLength {
    return _staticTGMemLen;
}

- (BOOL)supportIndirectCommandBuffers {
    return _supportIcb;
}

@end
