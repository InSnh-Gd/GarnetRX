/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m5_objc_state.cpp - Host ASan+UBSan unit tests for native Metal state
 * validation, bounds checking, fill chunking, library container detection,
 * variant hashing, and same-BO-different-offset batch-split tracking used by
 * the M5 pure-native Objective-C++ GarnetMetal.bundle shell.
 */
#include "native/gm_native_threadgroup_shape.h"
#include "native/gm_native_mtl_state.h"
#include "native/gm_native_managed_lifecycle.h"
#include "native/gm_native_mtl_gfx_state.h"
#include "native/gm_native_submit_lag.h"
#include "native/gm_native_compute_bindings.h"
#include "native/gm_native_kernel_bindings.h"
#include "native/gm_native_resource_sync_pure.h"

#include <array>
#include <cassert>
#include <thread>
#include <chrono>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <unordered_set>
#include <vector>

using namespace gm::native::mtl;

namespace {

constexpr uint64_t kCanonBaseA = 0x0000000100000000ull;
constexpr uint64_t kCanonBaseB = 0x0000000200000000ull;
constexpr uint64_t kNonCanonVa = 0x00FF000100000000ull;

void test_library_classification() {
    const uint8_t mtlb[4] = {'M', 'T', 'L', 'B'};
    const uint8_t fat[4]  = {0xCAu, 0xFEu, 0xBAu, 0xBEu};
    const uint8_t wrap[4] = {0xDEu, 0xC0u, 0x17u, 0x0Bu};
    const uint8_t raw[4]  = {0x42u, 0x43u, 0xC0u, 0xDEu};
    const uint8_t spv[4]  = {0x03u, 0x02u, 0x23u, 0x07u};
    const uint8_t tiny[2] = {'M', 'T'};

    assert(classify_library_data(mtlb, sizeof(mtlb)) == LibraryContainerKind::Metallib);
    assert(classify_library_data(fat, sizeof(fat)) == LibraryContainerKind::FatMetallib);
    assert(classify_library_data(wrap, sizeof(wrap)) == LibraryContainerKind::LlvmWrapper);
    assert(classify_library_data(raw, sizeof(raw)) == LibraryContainerKind::RawBitcode);
    assert(classify_library_data(spv, sizeof(spv)) == LibraryContainerKind::Invalid);
    assert(classify_library_data(tiny, sizeof(tiny)) == LibraryContainerKind::Invalid);
    assert(classify_library_data(nullptr, 16) == LibraryContainerKind::Invalid);

    /* Synthetic 2-kernel serialized v1 library container (OpenCL-on-Metal format). */
    auto put_u32 = [](std::vector<uint8_t> &buf, size_t off, uint32_t v) {
        buf[off + 0] = static_cast<uint8_t>(v & 0xFFu);
        buf[off + 1] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
        buf[off + 2] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
        buf[off + 3] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
    };
    auto append_u32 = [](std::vector<uint8_t> &buf, uint32_t v) {
        buf.push_back(static_cast<uint8_t>(v & 0xFFu));
        buf.push_back(static_cast<uint8_t>((v >> 8u) & 0xFFu));
        buf.push_back(static_cast<uint8_t>((v >> 16u) & 0xFFu));
        buf.push_back(static_cast<uint8_t>((v >> 24u) & 0xFFu));
    };
    auto append_u64 = [&](std::vector<uint8_t> &buf, uint64_t v) {
        append_u32(buf, static_cast<uint32_t>(v & 0xFFFFFFFFull));
        append_u32(buf, static_cast<uint32_t>(v >> 32u));
    };
    auto append_str = [](std::vector<uint8_t> &buf, const char *s) {
        for (const char *p = s; *p; ++p) buf.push_back(static_cast<uint8_t>(*p));
        buf.push_back(0u);
    };

    std::vector<uint8_t> ser(0x68u, 0u);
    put_u32(ser, 0u, 1u); /* version 1 */
    const uint32_t s10_off = static_cast<uint32_t>(ser.size());
    append_u32(ser, 0x00020008u);
    append_u32(ser, 0x00010001u);
    append_u32(ser, 2u); /* 2 functions */
    /* Entry 0: __entry_add1 at s28 rel 0 */
    append_u32(ser, 2u); append_u32(ser, 0u); append_u64(ser, 0ull); append_u64(ser, 0ull); append_u32(ser, 0xFCu);
    append_str(ser, "__entry_add1");
    /* Entry 1: __entry_mul2 at s28 rel 12 (4 + 8) */
    append_u32(ser, 2u); append_u32(ser, 0u); append_u64(ser, 8ull); append_u64(ser, 12ull); append_u32(ser, 0xFCu);
    append_str(ser, "__entry_mul2");
    const uint32_t s10_sz = static_cast<uint32_t>(ser.size()) - s10_off;
    put_u32(ser, 0x10u, s10_off);
    put_u32(ser, 0x14u, s10_sz);

    const uint32_t s28_off = static_cast<uint32_t>(ser.size());
    append_u32(ser, 8u);
    ser.insert(ser.end(), {0xDEu, 0xC0u, 0x17u, 0x0Bu, 0x01u, 0x02u, 0x03u, 0x04u});
    append_u32(ser, 8u);
    ser.insert(ser.end(), {0x42u, 0x43u, 0xC0u, 0xDEu, 0x05u, 0x06u, 0x07u, 0x08u});
    const uint32_t s28_sz = static_cast<uint32_t>(ser.size()) - s28_off;
    put_u32(ser, 0x28u, s28_off);
    put_u32(ser, 0x2Cu, s28_sz);

    const uint32_t s40_off = static_cast<uint32_t>(ser.size());
    append_u32(ser, 2u);
    append_str(ser, "__entry_add1");
    append_str(ser, "__entry_mul2");
    const uint32_t s40_sz = static_cast<uint32_t>(ser.size()) - s40_off;
    put_u32(ser, 0x40u, s40_off);
    put_u32(ser, 0x44u, s40_sz);

    assert(classify_library_data(ser.data(), ser.size()) == LibraryContainerKind::SerializedLibrary);
    std::vector<SerializedLibraryEntry> entries;
    std::string ser_err;
    assert(parse_serialized_library_v1(ser.data(), ser.size(), entries, ser_err));
    assert(entries.size() == 2u);
    assert(entries[0].name == "__entry_add1" && entries[0].bitcode_offset == s28_off + 4u && entries[0].bitcode_size == 8u && entries[0].mtlb_type == 2u);
    assert(entries[1].name == "__entry_mul2" && entries[1].bitcode_offset == s28_off + 16u && entries[1].bitcode_size == 8u && entries[1].mtlb_type == 2u);

    /* Fail-closed checks: bad bitcode magic and truncated section rejected. */
    std::vector<uint8_t> bad_magic = ser;
    bad_magic[s28_off + 4u] = 0x00u;
    assert(classify_library_data(bad_magic.data(), bad_magic.size()) == LibraryContainerKind::Invalid);
    assert(!parse_serialized_library_v1(bad_magic.data(), bad_magic.size(), entries, ser_err));
    assert(!parse_serialized_library_v1(ser.data(), s28_off + 8u, entries, ser_err));
}

void test_honest_capabilities_and_types() {
    /* Default matrix keeps every family honestly false (unwired subsystems stay NO). */
    assert(!supports_gpu_family(2001)); /* MTLGPUFamilyMac1 */
    assert(!supports_gpu_family(2002)); /* MTLGPUFamilyMac2 */
    assert(!supports_gpu_family(3001)); /* MTLGPUFamilyCommon1 */
    assert(!supports_gpu_family(3003)); /* MTLGPUFamilyCommon3 */
    assert(!supports_gpu_family(4002)); /* MTLGPUFamilyMacCatalyst2 */
    assert(!supports_gpu_family(5001)); /* MTLGPUFamilyMetal3 */
    assert(!supports_gpu_family(5002)); /* MTLGPUFamilyMetal4 */
    for (int64_t f = 1001; f <= 1010; ++f) {
        assert(!supports_gpu_family(f)); /* Apple1..10 always NO */
    }

    /* Readiness-flag progression tests (no drift, no false claims). */
    NativeCapabilityMatrix caps;
    caps.compute_ready = true;
    caps.render_ready = true;
    assert(!eval_supports_gpu_family(2002, caps)); /* Missing tiled_blit */
    assert(!eval_supports_gpu_family(5001, caps));

    caps.tiled_blit_ready = true;
    assert(eval_supports_gpu_family(2001, caps));
    assert(eval_supports_gpu_family(2002, caps));
    assert(eval_supports_gpu_family(3001, caps));
    assert(eval_supports_gpu_family(3003, caps));
    assert(eval_supports_gpu_family(4001, caps));
    assert(eval_supports_gpu_family(4002, caps));
    assert(eval_supports_gpu_family(5001, caps));
    assert(eval_supports_gpu_family(5002, caps));
    for (int64_t f = 1001; f <= 1010; ++f) {
        assert(!eval_supports_gpu_family(f, caps)); /* Apple1..10 ALWAYS NO */
    }

    /* WindowServer permanently blocks Metal 4 even when all flags are true. */
    caps.is_window_server = true;
    assert(eval_supports_gpu_family(2002, caps));
    assert(eval_supports_gpu_family(5001, caps));
    assert(!eval_supports_gpu_family(5002, caps));

    /* GARNET_NATIVE_CAP_OVERRIDE=1: diagnostic-only, non-WS discrete families only. */
    const NativeCapabilityMatrix empty;
    assert(native_cap_override_enabled(false, "1"));
    assert(!native_cap_override_enabled(false, "0"));
    assert(!native_cap_override_enabled(false, "true"));
    assert(!native_cap_override_enabled(false, "10"));
    assert(!native_cap_override_enabled(false, ""));
    assert(!native_cap_override_enabled(false, nullptr));
    assert(!native_cap_override_enabled(true, "1")); /* Ignored in WindowServer */

    assert(eval_supports_gpu_family(2002, empty, "1"));
    assert(eval_supports_gpu_family(3003, empty, "1"));
    assert(eval_supports_gpu_family(4002, empty, "1"));
    assert(eval_supports_gpu_family(5001, empty, "1"));
    assert(eval_supports_gpu_family(5002, empty, "1"));
    assert(!eval_supports_gpu_family(2002, empty, "0"));
    assert(!eval_supports_gpu_family(5001, empty, "true"));
    for (int64_t f = 1001; f <= 1010; ++f) {
        assert(!eval_supports_gpu_family(f, empty, "1")); /* Apple* ALWAYS NO even under override */
    }
    const int64_t kUnknownFams[] = {0, -1, 1000, 1011, 2000, 2003, 3004, 4003, 5000, 5003, 9999};
    for (int64_t f : kUnknownFams) {
        assert(!eval_supports_gpu_family(f, empty, "1")); /* Unknown ALWAYS NO even under override */
    }

    NativeCapabilityMatrix noMetal4;
    noMetal4.metal4_disabled = true;
    assert(!eval_supports_gpu_family(5002, noMetal4, "1"));
    assert(eval_supports_gpu_family(5001, noMetal4, "1"));

    NativeCapabilityMatrix wsEmpty;
    wsEmpty.is_window_server = true;
    assert(!eval_supports_gpu_family(2002, wsEmpty, "1"));
    assert(!eval_supports_gpu_family(5001, wsEmpty, "1"));
    assert(!eval_supports_gpu_family(5002, wsEmpty, "1"));

    assert(map_mtlb_function_type(0) == MtlFunctionType::Vertex);
    assert(map_mtlb_function_type(1) == MtlFunctionType::Fragment);
    assert(map_mtlb_function_type(2) == MtlFunctionType::Kernel);
    assert(map_mtlb_function_type(4) == MtlFunctionType::Visible);
    assert(map_mtlb_function_type(6) == MtlFunctionType::Intersection);
    assert(map_mtlb_function_type(7) == MtlFunctionType::Mesh);
    assert(map_mtlb_function_type(8) == MtlFunctionType::Object);
    assert(static_cast<uint64_t>(map_mtlb_function_type(255)) == 0ull);
}

void test_buffer_alloc_validation() {
    BufferAllocDecision dec;
    std::string err;
    constexpr uint64_t kMaxBytes = 16ull * 1024ull * 1024ull * 1024ull;

    /* Issue #21: Shared(DefaultCache) -> GTT on both Small-BAR and Full-BAR;
     * Shared(WriteCombined) and Managed -> VRAM on Full-BAR, GTT on Small-BAR. */
    assert(validate_buffer_alloc(4096, 0x0ull, kMaxBytes, false, dec, err) == MtlStatus::Ok);
    assert(dec.storage_mode == MtlStorageMode::Shared);
    assert(dec.cache_mode == MtlCpuCacheMode::DefaultCache);
    assert(!dec.is_private);
    assert(!dec.prefer_vram);

    assert(validate_buffer_alloc(4096, 0x0ull, kMaxBytes, true, dec, err) == MtlStatus::Ok);
    assert(!dec.prefer_vram);

    /* Non-WS >= 64 KiB Shared(DefaultCache) on Full-BAR prefers CPU-visible VRAM;
     * WindowServer, Small-BAR, and kill-switch overrides stay in HOST_CACHED GTT. */
    assert(validate_buffer_alloc(kSharedVramMinBytes, 0x0ull, kMaxBytes, true, dec, err, false, true) ==
           MtlStatus::Ok);
    assert(dec.prefer_vram);
    assert(validate_buffer_alloc(kSharedVramMinBytes, 0x0ull, kMaxBytes, true, dec, err, true, true) ==
           MtlStatus::Ok);
    assert(!dec.prefer_vram);
    assert(validate_buffer_alloc(kSharedVramMinBytes, 0x0ull, kMaxBytes, false, dec, err, false, true) ==
           MtlStatus::Ok);
    assert(!dec.prefer_vram);
    assert(validate_buffer_alloc(kSharedVramMinBytes, 0x0ull, kMaxBytes, true, dec, err, false, false) ==
           MtlStatus::Ok);
    assert(!dec.prefer_vram);
    assert(shared_vram_env_enabled(nullptr, nullptr));
    assert(!shared_vram_env_enabled("0", nullptr));
    assert(!shared_vram_env_enabled(nullptr, "0"));
    assert(shared_vram_env_enabled(nullptr, nullptr, "MyApp"));
    assert(!shared_vram_env_enabled(nullptr, nullptr, "VTEncoderXPCService"));
    assert(shared_vram_env_enabled("1", nullptr, "VTEncoderXPCService"));
    assert(shared_vram_min_bytes_from_env(nullptr) == kSharedVramMinBytes);
    assert(shared_vram_min_bytes_from_env("1536") == 1536ull * 1024ull);
    assert(shared_vram_min_bytes_from_env("bad") == kSharedVramMinBytes);

    assert(validate_buffer_alloc(4096, 0x1ull, kMaxBytes, true, dec, err) == MtlStatus::Ok);
    assert(dec.storage_mode == MtlStorageMode::Shared);
    assert(dec.cache_mode == MtlCpuCacheMode::WriteCombined);
    assert(dec.prefer_vram);
    assert(validate_buffer_alloc(4096, 0x1ull, kMaxBytes, false, dec, err) == MtlStatus::Ok);
    assert(!dec.prefer_vram);

    /* < 64 KiB Managed(DefaultCache) stays in cached GTT; >= 64 KiB prefers VRAM on Full-BAR. */
    assert(validate_buffer_alloc(4096, 0x10ull, kMaxBytes, true, dec, err) == MtlStatus::Ok);
    assert(dec.storage_mode == MtlStorageMode::Managed);
    assert(!dec.prefer_vram);
    assert(validate_buffer_alloc(kSharedVramMinBytes, 0x10ull, kMaxBytes, true, dec, err) == MtlStatus::Ok);
    assert(dec.prefer_vram);
    assert(validate_buffer_alloc(4096, 0x10ull, kMaxBytes, false, dec, err) == MtlStatus::Ok);
    assert(!dec.prefer_vram);

    /* Private -> VRAM regardless of BAR size. */
    assert(validate_buffer_alloc(4096, 0x20ull, kMaxBytes, false, dec, err) == MtlStatus::Ok);
    assert(dec.storage_mode == MtlStorageMode::Private);
    assert(dec.is_private);
    assert(dec.prefer_vram);

    /* Memoryless unsupported for buffers. */
    assert(validate_buffer_alloc(4096, 0x30ull, kMaxBytes, true, dec, err) == MtlStatus::Unsupported);

    /* Zero / overflow / exceeds working set / invalid enum values fail closed. */
    assert(validate_buffer_alloc(0, 0x0ull, kMaxBytes, true, dec, err) == MtlStatus::InvalidArgument);
    assert(validate_buffer_alloc(kMaxBytes + 1ull, 0x0ull, kMaxBytes, true, dec, err) == MtlStatus::OutOfBounds);
    assert(validate_buffer_alloc(std::numeric_limits<uint64_t>::max(), 0x0ull, 0, true, dec, err) == MtlStatus::InvalidArgument);
    assert(validate_buffer_alloc(4096, 0x50ull, kMaxBytes, true, dec, err) == MtlStatus::InvalidArgument);
    assert(validate_buffer_alloc(4096, 0x05ull, kMaxBytes, true, dec, err) == MtlStatus::InvalidArgument);
}

void test_buffer_binding_and_set_bytes() {
    uint64_t va = 0ull;
    std::string err;

    /* Valid zero & non-zero offsets. */
    assert(validate_buffer_binding(0, false, kCanonBaseA, 4096, 0, va, err) == MtlStatus::Ok);
    assert(va == kCanonBaseA);
    assert(validate_buffer_binding(3, false, kCanonBaseA, 4096, 256, va, err) == MtlStatus::Ok);
    assert(va == kCanonBaseA + 256ull);
    assert(validate_buffer_binding(30, false, kCanonBaseA, 4096, 4095, va, err) == MtlStatus::Ok);
    assert(va == kCanonBaseA + 4095ull);

    /* Nil buffer valid only with offset 0. */
    assert(validate_buffer_binding(1, true, 0, 0, 0, va, err) == MtlStatus::Ok);
    assert(va == 0ull);
    assert(validate_buffer_binding(1, true, 0, 0, 16, va, err) == MtlStatus::InvalidArgument);

    /* OOB index, OOB offset, non-canonical VA, overflow fail closed. */
    assert(validate_buffer_binding(31, false, kCanonBaseA, 4096, 0, va, err) == MtlStatus::OutOfBounds);
    assert(validate_buffer_binding(0, false, kCanonBaseA, 4096, 4096, va, err) == MtlStatus::OutOfBounds);
    assert(validate_buffer_binding(0, false, kNonCanonVa, 4096, 0, va, err) == MtlStatus::OutOfBounds);
    assert(validate_buffer_binding(0, false, std::numeric_limits<uint64_t>::max() - 16, 64, 32, va, err) == MtlStatus::OutOfBounds);

    /* setBytes limits: [1, 4096], index < 31, non-null pointer. */
    assert(validate_set_bytes(0, true, 4, err) == MtlStatus::Ok);
    assert(validate_set_bytes(30, true, 4096, err) == MtlStatus::Ok);
    assert(validate_set_bytes(0, true, 0, err) == MtlStatus::InvalidArgument);
    assert(validate_set_bytes(0, true, 4097, err) == MtlStatus::InvalidArgument);
    assert(validate_set_bytes(0, false, 4, err) == MtlStatus::InvalidArgument);
    assert(validate_set_bytes(31, true, 4, err) == MtlStatus::OutOfBounds);

    /* didModifyRange. */
    assert(validate_did_modify_range(4096, MtlStorageMode::Managed, 1024, 512, err) == MtlStatus::Ok);
    assert(validate_did_modify_range(4096, MtlStorageMode::Shared, 0, 4096, err) == MtlStatus::Ok);
    assert(validate_did_modify_range(4096, MtlStorageMode::Private, 0, 64, err) == MtlStatus::InvalidArgument);
    assert(validate_did_modify_range(4096, MtlStorageMode::Managed, 4000, 200, err) == MtlStatus::OutOfBounds);

    /* Blit synchronizeResource: / synchronizeTexture:slice:level: truth table. */
    bool needs_sync = false;
    assert(validate_blit_synchronize_resource(false, true, MtlStorageMode::Managed, needs_sync, err) ==
           MtlStatus::InvalidArgument);
    assert(validate_blit_synchronize_resource(true, false, MtlStorageMode::Managed, needs_sync, err) ==
           MtlStatus::InvalidArgument);
    assert(validate_blit_synchronize_resource(true, true, MtlStorageMode::Managed, needs_sync, err) ==
           MtlStatus::Ok && needs_sync);
    assert(validate_blit_synchronize_resource(true, true, MtlStorageMode::Shared, needs_sync, err) ==
           MtlStatus::Ok && !needs_sync);
    assert(validate_blit_synchronize_resource(true, true, MtlStorageMode::Private, needs_sync, err) ==
           MtlStatus::Ok && !needs_sync);

    assert(validate_blit_synchronize_texture(false, true, MtlStorageMode::Managed, 0, 2, 0, 4, needs_sync, err) ==
           MtlStatus::InvalidArgument);
    assert(validate_blit_synchronize_texture(true, false, MtlStorageMode::Managed, 0, 2, 0, 4, needs_sync, err) ==
           MtlStatus::InvalidArgument);
    assert(validate_blit_synchronize_texture(true, true, MtlStorageMode::Managed, 2, 2, 0, 4, needs_sync, err) ==
           MtlStatus::OutOfBounds);
    assert(validate_blit_synchronize_texture(true, true, MtlStorageMode::Managed, 0, 2, 4, 4, needs_sync, err) ==
           MtlStatus::OutOfBounds);
    assert(validate_blit_synchronize_texture(true, true, MtlStorageMode::Managed, 1, 2, 3, 4, needs_sync, err) ==
           MtlStatus::Ok && needs_sync);
    assert(validate_blit_synchronize_texture(true, true, MtlStorageMode::Shared, 0, 1, 0, 1, needs_sync, err) ==
           MtlStatus::Ok && !needs_sync);
}

void test_dispatch_validation() {
    std::string err;
    bool nonUniform = false;

    assert(validate_dispatch_threadgroups(4, 1, 1, 64, 1, 1, 1024, err) == MtlStatus::Ok);
    assert(validate_dispatch_threadgroups(1, 1, 1, 32, 32, 1, 1024, err) == MtlStatus::Ok);
    assert(validate_dispatch_threadgroups(0, 1, 1, 64, 1, 1, 1024, err) == MtlStatus::InvalidArgument);
    assert(validate_dispatch_threadgroups(1, 1, 1, 0, 1, 1, 1024, err) == MtlStatus::InvalidArgument);
    assert(validate_dispatch_threadgroups(1, 1, 1, 64, 32, 1, 1024, err) == MtlStatus::InvalidArgument);
    assert(validate_dispatch_threadgroups(1, 1, 1, 512, 1, 1, 256, err) == MtlStatus::InvalidArgument);
    assert(validate_dispatch_threadgroups(1, 1, 1, 1025, 1, 1, 1024, err) == MtlStatus::InvalidArgument);

    /* Uniform dispatchThreads. */
    assert(validate_dispatch_threads(256, 1, 1, 64, 1, 1, 1024, nonUniform, err) == MtlStatus::Ok);
    assert(!nonUniform);

    /* Non-uniform (ragged) dispatchThreads. */
    assert(validate_dispatch_threads(137, 1, 1, 64, 1, 1, 1024, nonUniform, err) == MtlStatus::Ok);
    assert(nonUniform);
    assert(validate_dispatch_threads(64, 17, 1, 64, 8, 1, 1024, nonUniform, err) == MtlStatus::Ok);
    assert(nonUniform);

    /* Overflowing local multiplication guard. */
    const uint64_t huge = std::numeric_limits<uint64_t>::max();
    assert(validate_dispatch_threads(16, 1, 1, huge, 2, 1, 1024, nonUniform, err) == MtlStatus::InvalidArgument);
    assert(validate_dispatch_threads(huge, 1, 1, 64, 1, 1, 1024, nonUniform, err) == MtlStatus::InvalidArgument);
}

void test_blit_copy_and_fill_planning() {
    BufferCopyValidation cv;
    BufferFillValidation fv;
    std::string err;

    /* Valid disjoint copy. */
    assert(validate_buf_copy(kCanonBaseA, 4096, 256, kCanonBaseB, 4096, 512, 1024, cv, err) == MtlStatus::Ok);
    assert(!cv.is_noop && cv.src_va == kCanonBaseA + 256 && cv.dst_va == kCanonBaseB + 512);

    /* Zero-size copy is valid no-op when offsets are in range. */
    assert(validate_buf_copy(kCanonBaseA, 4096, 4096, kCanonBaseB, 4096, 0, 0, cv, err) == MtlStatus::Ok);
    assert(cv.is_noop);

    /* Non-overlapping same-buffer copy succeeds. */
    assert(validate_buf_copy(kCanonBaseA, 4096, 0, kCanonBaseA, 4096, 1024, 512, cv, err) == MtlStatus::Ok);

    /* Overlapping same-buffer copy fails closed. */
    assert(validate_buf_copy(kCanonBaseA, 4096, 0, kCanonBaseA, 4096, 256, 512, cv, err) == MtlStatus::Overlap);

    /* OOB copy fails closed. */
    assert(validate_buf_copy(kCanonBaseA, 4096, 3072, kCanonBaseB, 4096, 0, 2048, cv, err) == MtlStatus::OutOfBounds);

    /* Fill validation + chunking. */
    assert(validate_buf_fill(kCanonBaseA, 4096, 128, 300, fv, err) == MtlStatus::Ok);
    assert(!fv.is_noop && fv.dst_va == kCanonBaseA + 128 && fv.size == 300);
    assert(validate_buf_fill(kCanonBaseA, 4096, 4096, 0, fv, err) == MtlStatus::Ok);
    assert(fv.is_noop);
    assert(validate_buf_fill(kCanonBaseA, 4096, 4000, 200, fv, err) == MtlStatus::OutOfBounds);

    /* A read-only host import must be refused at encode time: the GPU PTE has no write bit and would fault. */
    assert(validate_buf_copy(kCanonBaseA, 4096, 0, kCanonBaseB, 4096, 0, 1024, cv, err, true) == MtlStatus::InvalidArgument);
    assert(err.find("read-only") != std::string::npos);
    assert(validate_buf_fill(kCanonBaseA, 4096, 0, 1024, fv, err, true) == MtlStatus::InvalidArgument);
    assert(err.find("read-only") != std::string::npos);

    assert(choose_fill_pattern_bytes(0) == 0ull);
    assert(choose_fill_pattern_bytes(17) == kFillMinPatternBytes);
    assert(choose_fill_pattern_bytes(5000) == 8192ull);
    assert(choose_fill_pattern_bytes(1024ull * 1024ull * 16ull) == kFillMaxPatternBytes);

    std::vector<SdmaCopyChunk> chunks;
    const uint64_t total = 300000ull;
    const uint64_t pat = choose_fill_pattern_bytes(total);
    assert(plan_fill_chunks(kCanonBaseA, kCanonBaseB, total, pat, chunks, err) == MtlStatus::Ok);
    assert(chunks.size() == 2u);
    assert(chunks[0].src_va == kCanonBaseB && chunks[0].dst_va == kCanonBaseA && chunks[0].byte_count == pat);
    assert(chunks[1].src_va == kCanonBaseB && chunks[1].dst_va == kCanonBaseA + pat &&
           chunks[1].byte_count == total - pat);

    /* Overlapping pattern and destination rejected. */
    assert(plan_fill_chunks(kCanonBaseA, kCanonBaseA, 8192, 4096, chunks, err) == MtlStatus::Overlap);
}

void test_batch_aliasing_and_variant_keys() {
    std::vector<std::vector<BindingRef>> prior;
    prior.push_back({{kCanonBaseA, 0, 4096}, {kCanonBaseB, 0, 4096}});

    /* Same BO + same offset -> safe to coalesce in same batch. */
    assert(!batch_has_same_bo_diff_offset(prior, {{kCanonBaseA, 0, 4096}}));
    /* Disjoint BO -> safe to coalesce. */
    assert(!batch_has_same_bo_diff_offset(prior, {{kCanonBaseB + 0x10000ull, 0, 4096}}));
    /* Same BO + DIFFERENT offset -> must split batch so HOST_VISIBLE barrier fires. */
    assert(batch_has_same_bo_diff_offset(prior, {{kCanonBaseA, 256, 4096}}));

    /* Variant key hashing sanity. */
    std::unordered_set<PipelineVariantKey, PipelineVariantKeyHash> set;
    set.insert({64, 1, 1, false});
    set.insert({64, 1, 1, true});
    set.insert({32, 1, 1, false});
    /* The folded indirect-grid compiler ABI is a distinct PSO variant; it must
     * never alias the ordinary stage-table kernel at the same local size. */
    set.insert({64, 1, 1, false, true});
    assert(set.size() == 4u);

    uint32_t reqd[3] = {16, 16, 1};
    uint32_t out[3] = {0, 0, 0};
    choose_default_local_size(reqd, out);
    assert(out[0] == 16 && out[1] == 16 && out[2] == 1);

    uint32_t zero[3] = {0, 0, 0};
    choose_default_local_size(zero, out);
    assert(out[0] == 64 && out[1] == 1 && out[2] == 1);
}

static void test_compute_tensor_bindings() {
    ComputeTensorBindings bindings;
    gm::native::NativeTensorGpuDescriptor desc;
    desc.address = kCanonBaseA + 256;
    desc.rank = 3;
    desc.element_bytes = 4;
    assert(!bindings.matches(3, 3, desc));
    assert(bindings.add(3, 3, 3, 4, true));
    assert(bindings.add(30, 2, 16, 2, false));
    assert(bindings.mask == ((1u << 3) | (1u << 30)));
    assert(bindings.descriptorMask == (1u << 3));
    assert(!bindings.add(3, 3, 29, 4, false));
    assert(!bindings.add(31, 3, 3, 4, true));
    assert(!bindings.add(UINT32_MAX, 3, 3, 4, true));
    assert(!bindings.add(1, 0, 3, 4, true));
    assert(!bindings.add(1, 17, 3, 4, true));
    assert(!bindings.add(1, 2, 0, 4, true));
    assert(!bindings.add(1, 2, 3, 0, true));
    assert(!bindings.add(1, 2, ComputeTensorBindings::kInt4, 0, false));
    assert(bindings.add(1, 2, ComputeTensorBindings::kInt4, 0, true));
    assert(bindings.matches(3, 3, desc));
    assert(!bindings.matches(3, 29, desc));
    desc.rank = 2;
    desc.element_bytes = 0;
    assert(bindings.matches(1, ComputeTensorBindings::kInt4, desc));
    assert(!bindings.matches(1, ComputeTensorBindings::kUint4, desc));
    desc.rank = 3;
    desc.element_bytes = 4;
    assert(!bindings.matches(31, 3, desc));
    assert(!bindings.matches(30, 16, desc));
    desc.rank = 2;
    assert(!bindings.matches(3, 3, desc));
    assert(!bindings.matches(30, 16, desc));
    desc.element_bytes = 2;
    assert(bindings.matches(30, 16, desc));
    desc.address = 0;
    assert(!bindings.matches(30, 16, desc));
}

static void test_compute_image_table() {
    assert(binding_range(127, 1, 128) && binding_range(128, 0, 128));
    assert(!binding_range(128, 1, 128) && !binding_range(SIZE_MAX, 2, 128));
    assert(!binding_range(1, SIZE_MAX, 16));
    ComputeImageTable table;
    const uint64_t buffers[] = {0x1000, 0};
    const uint32_t local[] = {8, 8, 1}, groups[] = {3, 4, 1}, grid[] = {19, 0, 0};
    assert(table.init(buffers, 2, 0x9000, local, groups, grid));
    table.setLength(0, 42);
    table.setLength(30, UINT64_MAX);
    auto word = [&](size_t offset) {
        uint32_t result;
        std::memcpy(&result, table.bytes + offset, sizeof(result));
        return result;
    };
    assert(word(0) == 0x1000 && word(8) == 0x9000 && word(240) == 0x9000);
    assert(word(400) == 19 && word(404) == 32 && word(408) == 1);
    assert(word(416) == 3 && word(420) == 4 && word(424) == 1);
    assert(word(432) == 8 && word(436) == 8 && word(440) == 1);
    assert(word(512) == 42 && word(632) == UINT32_MAX);
    assert(word(1024) == 0 && word(5120) == 0);
    const uint32_t huge[] = {3, UINT32_MAX, 1};
    assert(!table.init(buffers, 2, 0x9000, local, huge, grid));
}

static void test_cross_queue_resource_writer_tracking() {
    using gm::native::PendingGpuEngine;
    using gm::native::PendingGpuTicket;
    using namespace gm::native::resource_sync;

    std::vector<PendingGpuTicket> pending;
    track_ticket(pending, {PendingGpuEngine::Gfx, 11ull, 3ull});
    track_ticket(pending, {PendingGpuEngine::Gfx, 17ull, 5ull});
    track_ticket(pending, {PendingGpuEngine::Compute, 23ull, 0ull});
    track_ticket(pending, {PendingGpuEngine::Gfx, 0ull, 0ull});
    assert(pending.size() == 2u);
    assert(pending[0].engine == PendingGpuEngine::Gfx &&
           pending[0].seqno == 17ull && pending[0].comp_seqno == 5ull);
    assert(pending[1].engine == PendingGpuEngine::Compute && pending[1].seqno == 23ull);

    /* A separate queue must consume the writer ticket before CPU readback;
     * taking the set is the one-shot handoff after all waits complete. */
    auto taken = take_tickets(pending);
    assert(taken.size() == 2u && pending.empty());
    assert(ticket_has_work(taken[0]) && ticket_has_work(taken[1]));
    assert(needs_core_animation_flush(true, true));
    assert(!needs_core_animation_flush(true, false));
    assert(!needs_core_animation_flush(false, true));

    /* UMQ seqnos are numerically larger because bit 59 is a ring tag. A later
     * untagged kernel-ring writer must not be discarded by std::max(UMQ, kernel)
     * or a Managed read can race the render and return a blank icon. */
    pending.clear();
    const uint64_t umq = 1ull << 59;
    track_ticket(pending, {PendingGpuEngine::Gfx, umq | 11ull, 0ull});
    track_ticket(pending, {PendingGpuEngine::Gfx, 17ull, 0ull});
    assert(pending.size() == 2u);
    assert(pending[0].seqno == (umq | 11ull));
    assert(pending[1].seqno == 17ull);
}

void test_compute_gl2_barrier_policy() {
    assert(!native_strict_gl2_env_enabled(nullptr));
    assert(!native_strict_gl2_env_enabled("0"));
    assert(native_strict_gl2_env_enabled("1"));

    /* Initial cold sync: external_dirty_gen(1) > synced(0) forces GL2_INV even for Private-only. */
    ComputeGl2BarrierInput in{};
    in.has_cpu_accessible_read = false;
    in.has_cpu_accessible_write = false;
    auto d = plan_compute_gl2_barriers(in);
    assert(!d.skip_start_barrier);
    assert(d.skip_end_host_barrier);

    /* Steady-state consecutive Private compute CBs: IB-end GL2_WB skips by default,
     * while IB-start GL2_INV stays enabled unless allow_lazy_start=true (opt-in). */
    in.synced_external_gen = in.external_dirty_gen;
    in.synced_cpu_wait_epoch = in.cpu_wait_epoch;
    d = plan_compute_gl2_barriers(in);
    assert(!d.skip_start_barrier);
    assert(d.skip_end_host_barrier);

    /* Opt-in GARNET_NATIVE_LAZY_START_GL2=1 (allow_lazy_start=true) enables start GL2_INV elision. */
    assert(!native_gl2_lazy_start_env(nullptr) && !native_gl2_lazy_start_env("0"));
    assert(native_gl2_lazy_start_env("1"));
    in.allow_lazy_start = true;
    d = plan_compute_gl2_barriers(in);
    assert(d.skip_start_barrier);
    assert(d.skip_end_host_barrier);

    /* CPU wait epoch bump does NOT force GL2_INV for Private-only batches, DOES force for Shared reads. */
    in.cpu_wait_epoch = 2ull;
    d = plan_compute_gl2_barriers(in);
    assert(d.skip_start_barrier);
    in.has_cpu_accessible_read = true;
    d = plan_compute_gl2_barriers(in);
    assert(!d.skip_start_barrier);

    /* Pipelined Shared reads MUST still emit GL2_INV even without an intervening CPU wait
     * (CPU can update double/ring-buffered MTYPE_NC Shared buffers asynchronously), and
     * CPU-accessible writes keep IB-end GL2_WB. */
    in.synced_cpu_wait_epoch = 2ull;
    in.has_cpu_accessible_write = true;
    d = plan_compute_gl2_barriers(in);
    assert(!d.skip_start_barrier);
    assert(!d.skip_end_host_barrier);

    /* Private-only batch again keeps GL2 hot unless external dirty/strict/WindowServer triggers. */
    in.has_cpu_accessible_read = false;
    in.has_cpu_accessible_write = false;
    d = plan_compute_gl2_barriers(in);
    assert(d.skip_start_barrier && d.skip_end_host_barrier);

    /* External SDMA/GFX/Managed/IOSurface dirty gen or strict/WindowServer fail closed. */
    in.external_dirty_gen = 2ull;
    assert(!plan_compute_gl2_barriers(in).skip_start_barrier);
    in.synced_external_gen = 2ull;
    in.managed_needs_gl2_inv = true;
    assert(!plan_compute_gl2_barriers(in).skip_start_barrier);
    in.managed_needs_gl2_inv = false;
    in.strict_gl2 = true;
    d = plan_compute_gl2_barriers(in);
    assert(!d.skip_start_barrier && !d.skip_end_host_barrier);
    in.strict_gl2 = false;
    in.is_window_server = true;
    in.has_cpu_accessible_write = false;
    d = plan_compute_gl2_barriers(in);
    assert(!d.skip_start_barrier && !d.skip_end_host_barrier);

    /* Read-only Shared buffer: emits start GL2_INV, skips redundant end GL2_WB. */
    in = {};
    in.allow_lazy_start = true;
    in.external_dirty_gen = 1ull;
    in.synced_external_gen = 1ull;
    in.cpu_wait_epoch = 1ull;
    in.synced_cpu_wait_epoch = 1ull;
    in.has_cpu_accessible_read = true;
    in.has_cpu_accessible_write = false;
    d = plan_compute_gl2_barriers(in);
    assert(!d.skip_start_barrier);
    assert(d.skip_end_host_barrier);

    /* Split-bisect overrides: GARNET_NATIVE_GL2_NO_SKIP_START=1 / NO_SKIP_END=1. */
    assert(!native_gl2_no_skip_start_env(nullptr) && !native_gl2_no_skip_start_env("0"));
    assert(native_gl2_no_skip_start_env("1"));
    assert(!native_gl2_no_skip_end_env(nullptr) && !native_gl2_no_skip_end_env("0"));
    assert(native_gl2_no_skip_end_env("1"));

    in.has_cpu_accessible_read = false;
    in.has_cpu_accessible_write = false;
    in.no_skip_start = true;
    in.no_skip_end = false;
    d = plan_compute_gl2_barriers(in);
    assert(!d.skip_start_barrier && d.skip_end_host_barrier);

    in.no_skip_start = false;
    in.no_skip_end = true;
    d = plan_compute_gl2_barriers(in);
    assert(d.skip_start_barrier && !d.skip_end_host_barrier);
}

static void test_inline_commit_and_shared_write_detection() {
    /* Inline commit/retire policy: default-ON outside WindowServer; kill-switch =1 disables. */
    assert(native_inline_commit_enabled(false, nullptr));
    assert(native_inline_commit_enabled(false, "0"));
    assert(!native_inline_commit_enabled(false, "1"));
    assert(!native_inline_commit_enabled(true, nullptr));
    assert(!native_inline_commit_enabled(true, "0"));
    assert(!native_commit_runs_inline(false, false, 0ull, false));
    assert(native_commit_runs_inline(false, true, 0ull, false));
    assert(native_commit_runs_inline(true, false, 0ull, false));
    assert(!native_commit_runs_inline(true, true, 1ull, false));
    assert(!native_commit_runs_inline(true, true, 0ull, true));

    /* A submission may only lag its caller when nobody else can observe it. */
    assert(native_submit_may_lag(false, false, false));
    assert(!native_submit_may_lag(true, false, false));
    assert(!native_submit_may_lag(false, true, false));
    assert(!native_submit_may_lag(false, false, true));
    {
        gm::native::SubmitLagTracker lag;
        const int a = 0, b = 0;
        assert(lag.may_follow(&a, 0u) && !lag.may_follow(&a, 1u));
        lag.wait_other_queues(&a);
        const uint64_t t1 = lag.begin(&a);
        const uint64_t t2 = lag.begin(&a);
        /* Work that may block an event wait sits in the queue: no lag behind it. */
        assert(lag.may_follow(&a, 2u) && !lag.may_follow(&a, 3u) && lag.may_follow(&b, 0u));
        lag.wait_other_queues(&a); /* its own queue keeps the order */
        std::atomic<bool> passed{false};
        std::thread other([&] {
            lag.wait_other_queues(&b);
            passed.store(true);
        });
        lag.end(t1);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        assert(!passed.load());
        lag.end(t2);
        other.join();
        assert(passed.load() && lag.may_follow(&a, 0u));
    }

    /* Buffer write detection: RO Shared buffers return false, RW/untracked fail closed (true). */
    const uint64_t kBase = 0x100000000ull;
    const uint64_t kLen = 4096ull;
    const gm_native_bo_access_t ro_ranges[1] = {{kBase, 0ull, kLen, GM_NATIVE_HAZARD_ACCESS_READ}};
    assert(!native_compute_buffer_may_write(kBase, kLen, nullptr, 0u, nullptr, 0u, ro_ranges, 1u));
    const gm_native_bo_access_t rw_ranges[1] = {
        {kBase, 0ull, kLen, GM_NATIVE_HAZARD_ACCESS_READ | GM_NATIVE_HAZARD_ACCESS_WRITE}};
    assert(native_compute_buffer_may_write(kBase, kLen, nullptr, 0u, nullptr, 0u, rw_ranges, 1u));
    /* Unmatched range fails closed. */
    const gm_native_bo_access_t other_ranges[1] = {{kBase + 0x10000ull, 0ull, kLen, GM_NATIVE_HAZARD_ACCESS_READ}};
    assert(native_compute_buffer_may_write(kBase, kLen, nullptr, 0u, nullptr, 0u, other_ranges, 1u));
    /* Access-flag fallback path: RO vs RW vs missing flags. */
    const uint64_t vas[2] = {kBase + 64ull, kBase + 0x20000ull};
    const uint32_t flags_ro[2] = {GM_NATIVE_HAZARD_ACCESS_READ, GM_NATIVE_HAZARD_ACCESS_WRITE};
    assert(!native_compute_buffer_may_write(kBase, kLen, vas, 2u, flags_ro, 2u, nullptr, 0u));
    const uint32_t flags_rw[2] = {GM_NATIVE_HAZARD_ACCESS_WRITE, GM_NATIVE_HAZARD_ACCESS_READ};
    assert(native_compute_buffer_may_write(kBase, kLen, vas, 2u, flags_rw, 2u, nullptr, 0u));
    assert(native_compute_buffer_may_write(kBase, kLen, vas, 2u, nullptr, 0u, nullptr, 0u));

    /* Compact ComputeImageTable sizing: 2-tex no-sampler shrinks 5632B -> 1280B; samplers/full stays 5632B. */
    assert(ComputeImageTable::compactSizeBytes(1u, true, false, false, false) == 1280u);
    assert(ComputeImageTable::compactSizeBytes(0u, false, false, false, false) == 1024u);
    assert(ComputeImageTable::compactSizeBytes(1u, true, true, false, false) == ComputeImageTable::fullSizeBytes);
    assert(ComputeImageTable::compactSizeBytes(1u, true, false, true, false) == ComputeImageTable::fullSizeBytes);
    assert(ComputeImageTable::compactSizeBytes(1u, true, false, false, true) == ComputeImageTable::fullSizeBytes);

    /* Post-NIR NativeKernelBindings live/written buffer mask serialization + legacy backwards compat. */
    gm::native::NativeKernelBindings kb{};
    assert(kb.live_buffer_mask == 0x7FFFFFFFu && kb.written_buffer_mask == 0x7FFFFFFFu);
    const auto legacyWords = kb.to_words();
    assert(legacyWords.size() == 4u && (legacyWords[1] & 256u) == 0u);
    gm::native::NativeKernelBindings kbDec{};
    assert(gm::native::NativeKernelBindings::from_words(legacyWords, kbDec));
    assert(kbDec.live_buffer_mask == 0x7FFFFFFFu && kbDec.written_buffer_mask == 0x7FFFFFFFu);

    kb.live_buffer_mask = 0x5u;    /* slots 0, 2 live */
    kb.written_buffer_mask = 0x4u; /* slot 2 written, slot 0 RO */
    const auto maskWords = kb.to_words();
    assert(maskWords.size() == 6u && (maskWords[1] & 256u) != 0u);
    assert(gm::native::NativeKernelBindings::from_words(maskWords, kbDec));
    assert(kbDec.live_buffer_mask == 0x5u && kbDec.written_buffer_mask == 0x4u);

    kb.partition_oblivious = true;
    kb.imageblock_stride = 16u;
    assert(gm::native::NativeKernelBindings::from_words(kb.to_words(), kbDec));
    assert(kbDec.partition_oblivious && kbDec.imageblock_stride == 16u);
    assert(!kbDec.serves_any_grid);
    kb.serves_any_grid = true;
    assert(gm::native::NativeKernelBindings::from_words(kb.to_words(), kbDec) && kbDec.serves_any_grid);
    kb.partition_oblivious = false;
    assert(gm::native::NativeKernelBindings::from_words(kb.to_words(), kbDec) && !kbDec.partition_oblivious);

    /* GARNET_COMPUTE_INTERLEAVE env parsing & UMQ IB-end barrier elision helper. */
    assert(gm_native_compute_interleave_from_env(nullptr) == 64u);
    assert(gm_native_compute_interleave_from_env("") == 64u);
    assert(gm_native_compute_interleave_from_env("64") == 64u);
    assert(gm_native_compute_interleave_from_env("128") == 128u);
    assert(gm_native_compute_interleave_from_env("256") == 256u);
    assert(gm_native_compute_interleave_from_env("512") == 512u);
    assert(gm_native_compute_interleave_from_env("999") == 64u);

    assert(gm_native_umq_skip_ib_end_barrier(true, false, nullptr));
    assert(gm_native_umq_skip_ib_end_barrier(true, false, "0"));
    assert(!gm_native_umq_skip_ib_end_barrier(true, false, "1"));
    assert(!gm_native_umq_skip_ib_end_barrier(true, true, nullptr));
    assert(!gm_native_umq_skip_ib_end_barrier(false, false, nullptr));

    assert(gm_native_ib_start_barrier_kind(true, false) == GM_NATIVE_BARRIER_HOST_VISIBLE);
    assert(gm_native_ib_start_barrier_kind(true, true) == GM_NATIVE_BARRIER_HOST_VISIBLE);
    assert(gm_native_ib_start_barrier_kind(false, false) == GM_NATIVE_BARRIER_GL2_INV);
    assert(gm_native_ib_start_barrier_kind(false, true) == GM_NATIVE_BARRIER_L0_COHERENT);

    /* ManagedDualCopy > 1 GiB GTT shadow BO cap gate (16/32 GiB Full-BAR Navi 48). */
    assert(!gm::native::managed_dualcopy_length_eligible(32ull * 1024ull));
    assert(gm::native::managed_dualcopy_length_eligible(64ull * 1024ull));
    assert(gm::native::managed_dualcopy_length_eligible(1024ull * 1024ull * 1024ull));
    assert(!gm::native::managed_dualcopy_length_eligible(1024ull * 1024ull * 1024ull + 4096ull));

    uint32_t ibBuf[64] = {};
    gm_native_compute_ib_t ib{};
    assert(gm_native_ib_init(&ib, ibBuf, 64u));
    assert(gm_native_ib_emit_preamble(&ib, 0ull, 0u));
    const uint32_t preLen = ib.len_dw;
    assert(gm_native_ib_pad_only(&ib));
    assert((ib.len_dw & 7u) == 0u && ib.len_dw >= preLen && ib.len_dw < preLen + 8u);
    for (uint32_t k = preLen; k < ib.len_dw; ++k) assert(ibBuf[k] == GM_NATIVE_PM4_PKT3_NOP1);
}

void test_threadgroup_shape() {
    using namespace gm::native;
    uint32_t shape[2];
    assert(!native_threadgroup_shape_from_env("0", shape));
    assert(native_threadgroup_shape_from_env("256x4", shape) && shape[0] == 256u && shape[1] == 4u);
    /* Sizes that are too big or leave a wave half empty are ignored. */
    for (const char *bad : {"", "2048x1", "64x32", "10x3", "64", "x"})
        assert(native_threadgroup_shape_from_env(bad, shape) && shape[0] * shape[1] % 64u == 0u &&
               shape[0] * shape[1] <= 1024u);
    assert(native_threadgroup_shape_from_env(nullptr, shape));

    uint32_t out[3];
    const auto pick = [&](std::array<uint64_t, 3> threads, std::array<uint32_t, 3> local) {
        return native_pick_threadgroup_shape(threads.data(), local.data(), shape, out);
    };
    assert(pick({2117u, 2823u, 1u}, {256u, 4u, 1u}));
    assert(out[0] == shape[0] && out[1] == shape[1] && out[2] == 1u);
    assert(pick({37u, 13u, 5u}, {4u, 4u, 4u}));
    assert(!pick({2117u, 2823u, 1u}, {shape[0], shape[1], 1u})); /* already that size */
    assert(!pick({1u << 20, 1u, 1u}, {1024u, 1u, 1u}));          /* one row: nothing to gain */
    assert(!pick({0u, 8u, 1u}, {64u, 1u, 1u}));
    assert(!pick({uint64_t{1} << 32, 8u, 1u}, {64u, 1u, 1u}));
    assert(!pick({64u, 1u << 20, 1u}, {64u, 16u, 1u}));          /* more groups than the hardware counts */
    assert(!pick({64u, 8u, 70000u}, {64u, 8u, 4u}));
}

} // namespace

int main() {
    test_threadgroup_shape();
    test_compute_image_table();
    test_compute_tensor_bindings();
    test_library_classification();
    test_honest_capabilities_and_types();
    test_buffer_alloc_validation();
    test_buffer_binding_and_set_bytes();
    test_dispatch_validation();
    test_blit_copy_and_fill_planning();
    test_batch_aliasing_and_variant_keys();
    test_cross_queue_resource_writer_tracking();
    test_compute_gl2_barrier_policy();
    test_inline_commit_and_shared_write_detection();
    std::printf("test_native_m5_objc_state: PASS (all 13 pure-state/bounds suites)\n");
    return 0;
}
