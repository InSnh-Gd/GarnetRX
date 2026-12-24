// SPDX-License-Identifier: MIT
#include "native_sparse_vm_model.h"

#include <cstdio>

using namespace gm::native;

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL %d %s %s\n", __LINE__, #x, err.c_str()); return 1; } } while (0)

int main() {
    std::string err;
    constexpr uint64_t kBase = 0x123400000000ull;
    for (uint32_t page : {kSparsePageSize16KiB, kSparsePageSize64KiB}) {
        SparseGeometry g;
        CHECK(!build_sparse_buffer_geometry(0, page, g, err));
        CHECK(!build_sparse_buffer_geometry(100, 4096, g, err));
        CHECK(build_sparse_buffer_geometry(7ull * page - 5, page, g, err));
        CHECK(g.tile_count() == 7 && g.heap_tiles(6) == 1 && g.va_bytes % 65536 == 0 && g.va_bytes >= 7ull * page);
        uint32_t tile = 0;
        CHECK(g.tile(0, 0, 6, 0, 0, tile) && tile == 6 && !g.tile(0, 0, 7, 0, 0, tile) && !g.tile(0, 1, 0, 0, 0, tile));

        VmModel vm(kBase, g.va_bytes);
        SparsePages table;
        CHECK(table.init(g, kBase, [&](const NativeVmVaOp &op) { return vm.apply(op); }, err));
        CHECK(vm_matches(vm, table) && !table.mapped_bytes());
        CHECK(table.apply({{1, {7, 4ull * page, {}}}, {2, {7, 5ull * page, {}}}, {5, {9, 0, {}}}}, err));
        CHECK(vm_matches(vm, table) && table.mapped_bytes() == 3ull * page);
        /* Remap a bound tile, unmap another, ignore an unmap of an unmapped one. */
        CHECK(table.apply({{1, {9, 2ull * page, {}}}, {2, {}}, {3, {}}}, err));
        CHECK(vm_matches(vm, table) && table.mapped_bytes() == 2ull * page);
        CHECK(!table.apply({{7, {9, 0, {}}}}, err) && !table.apply({{0, {9, 1, {}}}}, err));
        CHECK(vm_matches(vm, table) && table.mapped_bytes() == 2ull * page);
        /* A failing operation leaves the resource fully unmapped, never partly. */
        vm.calls = 0;
        vm.failAfter = 2;
        CHECK(!table.apply({{0, {9, 0, {}}}, {4, {9, 0, {}}}}, err));
        vm.failAfter = 0;
        CHECK(vm_matches(vm, table) && !table.mapped_bytes());
        CHECK(!vm.clears);

        /* Physically contiguous neighbours are written as one mapping. */
        CHECK(table.apply({{0, {9, 0, {}}}}, err));
        vm.calls = 0;
        vm.failAfter = 1000;
        CHECK(table.apply({{1, {9, page, {}}}}, err));
        CHECK(vm.calls == 1 && vm.lastPages == 2 * page / 4096 && vm_matches(vm, table));
        vm.failAfter = 0;
        CHECK(table.apply({{0, {}}, {1, {}}}, err) && !vm.clears);

        /* The binding's owner is released when the tile is unmapped. */
        auto owner = std::make_shared<int>(0);
        CHECK(table.apply({{0, {9, 0, owner}}}, err));
        CHECK(owner.use_count() == 2);
        CHECK(table.apply({{0, {}}}, err));
        CHECK(owner.use_count() == 1);
        CHECK(table.close(err));
        for (const auto &p : vm.pages) CHECK(p.state == VmModel::State::Unmapped);
        CHECK(!table.apply({{0, {}}}, err));
    }
    std::puts("native sparse pages: PASS");
    return 0;
}
