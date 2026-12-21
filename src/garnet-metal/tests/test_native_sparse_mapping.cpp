// SPDX-License-Identifier: MIT
#include "gm_native_sparse_mapping.h"
#include "gm_native_compute_runner.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace gm::native;
#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "%d: %s: %s\n", __LINE__, #expr, error.c_str()); std::exit(1); } } while (0)

static void exercise(const SparseTextureDesc &desc, uint64_t page) {
    std::string error;
    SparseTileUpdateRequest req{};
    req.width = req.height = 1;
    req.use_explicit_heap_offset = true;
    req.explicit_heap_offset = page;
#ifdef __APPLE__
    NativeComputeRunner runner;
    CHECK(runner.init(error));
    auto allocate = [&](size_t size) {
        std::shared_ptr<NativeBuffer> b(new NativeBuffer, [&](NativeBuffer *p) {
            runner.free_buffer(*p);
            delete p;
        });
        CHECK(runner.alloc_buffer_aligned(size, false, 65536, *b, error) && b->cpu);
        return b;
    };
    auto heap = allocate(8 * page);
    auto output = allocate(page);
    NativeSparseMapping vm;
    std::memset(heap->cpu, 0x35, heap->size);
    std::memset(static_cast<uint8_t *>(heap->cpu) + 2 * page, 0xa7, page);
    std::memset(static_cast<uint8_t *>(heap->cpu) + 4 * page, 0x73, page);
    CHECK(vm.init(runner, desc, heap, error));
    auto read = [&](uint64_t address, unsigned char expected) {
        std::memset(output->cpu, 0, page);
        const auto result = runner.run_sdma_copies({{address, output->gpu_va, page}});
        if (!result.ok) error = result.error;
        CHECK(result.ok);
        for (size_t i = 0; i < page; ++i)
            CHECK(static_cast<uint8_t *>(output->cpu)[i] == expected);
    };
#else
    NativeSparseMapping vm;
    constexpr uint64_t base = 0x100000000ull;
    unsigned calls = 0, fail = 0;
    bool persistent = false;
    std::vector<int> ptes;
    auto submit = [&](const NativeVmVaOp &op) {
        ++calls;
        auto index = (op.va_address - base) / page;
        CHECK(!(op.map_size % page) && op.map_size);
        if (ptes.empty()) ptes.resize(op.map_size / page, -2);
        CHECK(index + op.map_size / page <= ptes.size());
        for (size_t i = 0; i < op.map_size / page; ++i) {
            auto &entry = ptes[index+i];
            if (op.operation == 4) {
                CHECK(op.bo_handle == 7 && op.vm_flags == 0x26 && entry != -2);
                entry = int(op.offset_in_bo / page + i);
            } else {
                CHECK(!op.bo_handle && !op.offset_in_bo);
                if (op.operation == 3) { CHECK(!op.vm_flags); entry = -2; }
                else { CHECK(op.operation == 1 && op.vm_flags == 0x10 && entry == -2); entry = -1; }
            }
        }
        // Model failure after a PTE change, including a failed TLB flush.
        return persistent || calls == fail ? -5 : 0;
    };
    fail = 1;
    CHECK(!vm.init_with_backend(desc, base, 7, 8*page, submit, error));
    CHECK(!vm.table() && ptes.front() == -2);
    CHECK(vm.init_with_backend(desc, base, 7, 8*page, submit, error));
#endif
    CHECK(vm.table() && vm.table()->layout().tail_size_in_bytes);
    auto bad = req;
    bad.origin_x = UINT32_MAX;
    CHECK(!vm.update(&bad, 1, error));
    bad = req;
    bad.explicit_heap_offset = 8 * page;
    CHECK(!vm.update(&bad, 1, error));
    CHECK(vm.update(&req, 1, error));
    SparseTileState tile;
    CHECK(vm.table()->query_tile_state(0, 0, 0, 0, 0, tile) && tile.mapped && tile.heap_offset == page);
#ifdef __APPLE__
    read(tile.virtual_va, 0x35);
#endif
    req.explicit_heap_offset = 2 * page;
    CHECK(vm.update(&req, 1, error));
    CHECK(vm.table()->query_tile_state(0, 0, 0, 0, 0, tile) && tile.heap_offset == 2 * page);
    auto tail = req;
    tail.mip_level = vm.table()->layout().first_mip_in_tail;
    tail.explicit_heap_offset = 4 * page;
    SparseTileUpdateRequest mixed[] = {tail, bad};
    CHECK(!vm.update(mixed, 2, error) && !vm.table()->is_mip_tail_mapped(0));
    mixed[1] = req;
    CHECK(vm.update(mixed, 2, error) && vm.table()->is_mip_tail_mapped(0));
    CHECK(!vm.update(&tail, 1, error));
    tail.width = 2;
    CHECK(!vm.update(&tail, 1, error));
    req.mode = SparseMapMode::Unmap;
    req.use_explicit_heap_offset = false;
#ifdef __APPLE__
    read(tile.virtual_va, 0xa7);
    read(vm.table()->virtual_va_base() + vm.table()->layout().tail_offset_in_slice, 0x73);
#else
    auto old = ptes;
    fail = calls + 2;
    CHECK(!vm.update(&req, 1, error) && vm.table() && ptes == old);
    CHECK(vm.table()->mapped_tile_count() == 1 && vm.table()->is_mip_tail_mapped(0));
    persistent = true;
    CHECK(!vm.update(&req, 1, error) && !vm.table());
    CHECK(!vm.update_tail(0, false, error) && !vm.update(&req, 1, error));
    persistent = false;
    CHECK(vm.recover(error) && ptes == old);
#endif
    CHECK(vm.update_tail(0, false, error));
    CHECK(vm.update(&req, 1, error));
    CHECK(vm.table()->heap_allocated_pages() == 0);
    CHECK(vm.close(error) && !vm.table());
#ifndef __APPLE__
    for (auto pte : ptes) CHECK(pte == -2);
#endif
    std::printf("PASS page=%llu map, remap, tail, unmap and clear\n", (unsigned long long)page);
}

int main() {
    SparseTextureDesc desc{};
    desc.width = desc.height = 512;
    desc.mipmap_levels = 8;
    desc.page_size = SparsePageSize::Size16KiB;
    exercise(desc, 16384);
    desc.page_size = SparsePageSize::Size64KiB;
    exercise(desc, 65536);
}
