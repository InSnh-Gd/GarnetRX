// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Kernel runtime integration for garnet::v030::VramSlabPoolT (O(1) power-of-two
// VRAM slab pool, 4 KiB..64 MiB buckets, ABA double-free guards) and
// garnet::v030::LowVaAllocatorT (<4 GiB coalescing window).
// Default-ON; controlled by boot-arg garnet-vram-slab=0 kill-switch.

#pragma once

#include <stdint.h>

class IOService;

namespace amdgpu {

struct DeviceContext;
struct GMCContext;
struct VRAMAllocation;
struct VramSlabRuntime;
struct VramLowVaTracker;

// Default ON; returns false only when boot-arg garnet-vram-slab=0 is set.
bool vram_slab_boot_on();

// Carve chunk-aligned slab arenas from gmc.vram_alloc / gmc.vram_alloc_hi and
// heap-allocate the slab pools. Safe fail-closed fallback to VRAMBumpAllocator.
void vram_slab_init(const DeviceContext &dev, GMCContext &gmc);
void vram_slab_destroy(GMCContext &gmc);

// Caller MUST hold gVramPoolLock (Rank 2).
// Allocates from the O(1) slab pool when enabled & size/align <= chunkBytes;
// falls back seamlessly to gmc.vram_alloc / gmc.vram_alloc_hi for >64 MiB or
// when slab chunks are saturated.
bool vram_align2m_on(); // boot-arg garnet-align2m=0 disables
bool vram_pool_alloc_locked(GMCContext &gmc, bool hi, uint64_t bytes, uint64_t align,
                            VRAMAllocation *out);

// Caller MUST hold gVramPoolLock (Rank 2).
// Routes slab-tagged allocations back to VramSlabPoolT with ABA double-free
// detection, and range-allocator allocations to VRAMBumpAllocator::free().
void vram_pool_free_locked(GMCContext &gmc, bool hi, const VRAMAllocation &a);

// Caller MUST hold gVramPoolLock (Rank 2).
uint64_t vram_slab_free_bytes_locked(const GMCContext &gmc, bool hi);

// Publish additive IORegistry slab telemetry properties on GarnetDriver.
void vram_slab_publish_ioreg(IOService *owner, const GMCContext &gmc);

// Per-session coalescing <4 GiB low-VA reservation tracker (heap-allocated).
// Caller MUST hold Session::lock (Rank 1).
VramLowVaTracker *vram_low_va_create();
void vram_low_va_destroy(VramLowVaTracker *&tracker);
void vram_low_va_reserve_fixed(VramLowVaTracker *&tracker, uint64_t va, uint64_t size);
void vram_low_va_release_range(VramLowVaTracker *tracker, uint64_t va, uint64_t size);
bool vram_low_va_alloc(VramLowVaTracker *&tracker, uint64_t size, uint64_t align, uint64_t *outVa);

} // namespace amdgpu
