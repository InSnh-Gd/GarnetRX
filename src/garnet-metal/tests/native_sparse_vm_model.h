// SPDX-License-Identifier: MIT
// A 4 KiB page model of the GPU VM: applies the VA operations a sparse page table issues.
#pragma once

#include "native/gm_native_sparse_pages.h"

#include <vector>

struct VmModel {
    enum class State : uint8_t { Unmapped, Prt, Memory };
    struct Page { State state = State::Unmapped; uint32_t handle = 0; uint64_t offset = 0; };
    uint64_t base = 0;
    std::vector<Page> pages;
    unsigned failAfter = 0; /* 0: never */
    unsigned calls = 0;
    uint64_t lastPages = 0;
    uint64_t clears = 0; /* pages ever left without a mapping */

    VmModel(uint64_t va, uint64_t bytes) : base(va), pages(bytes / 4096u) {}

    /* Returns 0, or -1 for an operation the kernel would refuse. */
    int apply(const gm::native::NativeVmVaOp &op) {
        using namespace gm::native;
        if (failAfter && ++calls == failAfter) return -5;
        if (op.operation == kAmdgpuVaOpReplace) lastPages = op.map_size / 4096u;
        if (op.va_address < base || (op.va_address - base) % 4096u || !op.map_size || op.map_size % 4096u ||
            op.offset_in_bo % 4096u) return -1;
        const uint64_t first = (op.va_address - base) / 4096u, count = op.map_size / 4096u;
        if (first + count > pages.size()) return -1;
        for (uint64_t i = 0; i < count; ++i) {
            Page &p = pages[first + i];
            if (op.operation == kAmdgpuVaOpClear) {
                ++clears;
                p = {};
            } else if (op.operation == kAmdgpuVaOpMap) {
                if (p.state != State::Unmapped || op.bo_handle || op.vm_flags != kVmFlagPrt) return -1;
                p = {State::Prt, 0, 0};
            } else if (op.operation == kAmdgpuVaOpReplace && !op.bo_handle) {
                if (p.state == State::Unmapped || op.offset_in_bo || op.vm_flags != kVmFlagPrt) return -1;
                p = {State::Prt, 0, 0};
            } else if (op.operation == kAmdgpuVaOpReplace) {
                if (p.state == State::Unmapped || op.vm_flags != (kVmFlagReadable | kVmFlagWriteable | kVmFlagMtypeNc)) return -1;
                p = {State::Memory, op.bo_handle, op.offset_in_bo + i * 4096u};
            } else {
                return -1;
            }
        }
        return 0;
    }
};

/* Every page of the resource is exactly what its tile's binding says, and never unmapped. */
inline bool vm_matches(const VmModel &vm, const gm::native::SparsePages &table) {
    const auto &g = table.geometry();
    std::vector<VmModel::Page> want(vm.pages.size(), {VmModel::State::Prt, 0, 0});
    for (uint32_t t = 0; t < g.tile_count(); ++t) {
        const auto b = table.binding(t);
        if (!b) continue;
        for (uint32_t i = g.first[t]; i < g.first[t + 1]; ++i)
            want[g.pages[i]] = {VmModel::State::Memory, b.handle, b.offset + uint64_t{i - g.first[t]} * 4096u};
    }
    for (size_t i = 0; i < want.size(); ++i)
        if (vm.pages[i].state != want[i].state || vm.pages[i].handle != want[i].handle ||
            vm.pages[i].offset != want[i].offset) return false;
    return true;
}
