// SPDX-License-Identifier: MIT
#include "gm_native_sparse_sync.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace gm::native;
using Engine = NativeSparseQueue::Engine;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "line %d: %s: %s\n", __LINE__, #x, error.c_str()); std::exit(1); } } while (0)

static void exercise(SparsePageSize size, uint64_t page) {
    std::string error;
    SparseTextureDesc desc{};
    desc.width = desc.height = 512;
    desc.mipmap_levels = 8;
    desc.page_size = size;
    SparseTileUpdateRequest req{};
    req.width = req.height = 1;
    req.use_explicit_heap_offset = true;
    auto vm = std::make_unique<NativeSparseMapping>();
#ifdef __APPLE__
    NativeComputeRunner runner;
    CHECK(runner.init(error));
    auto allocate = [&](uint64_t bytes) {
        std::shared_ptr<NativeBuffer> b(new NativeBuffer, [&](NativeBuffer *p) {
            runner.free_buffer(*p);
            delete p;
        });
        CHECK(runner.alloc_buffer_aligned(bytes, false, 65536, *b, error) && b->cpu);
        return b;
    };
    auto heap = allocate(8 * page);
    auto input = allocate(page);
    auto output = allocate(page);
    auto prior = allocate(page);
    for (unsigned i = 0; i < 8; ++i)
        std::memset(static_cast<uint8_t *>(heap->cpu) + i * page, i + 1, page);
    CHECK(vm->init(runner, desc, heap, error));
    NativeCompiledKernel kernel;
    CHECK(runner.compile_meta_buffer_copy(kernel, error));
    NativeSparseQueue queue(std::move(vm), runner);
    auto verify = [&](const NativeBuffer &buf, uint8_t value) {
        for (size_t i = 0; i < page; ++i)
            CHECK(static_cast<const uint8_t *>(buf.cpu)[i] == value);
    };
    auto compute = [&](bool tail, uint8_t expected) {
        std::memset(output->cpu, 0, page);
        CHECK(queue.submit(Engine::Compute, [&](const auto &table, const NativeSubmitOptions &opts,
                                              uint64_t &ticket, std::string &err) {
            auto va = table.virtual_va_base();
            if (tail) {
                CHECK(table.is_mip_tail_mapped(0));
                va += table.layout().tail_offset_in_slice;
            } else {
                SparseTileState tile;
                CHECK(table.query_tile_state(0, 0, 0, 0, 0, tile) && tile.mapped);
                va = tile.virtual_va;
            }
            auto result = runner.run_meta_buffer_copies(kernel, {{va, output->gpu_va, page}}, opts);
            ticket = result.seqno;
            err = result.error;
            return result.ok && result.used_umq && ticket != 0;
        }, error));
        CHECK(queue.drain(error));
        verify(*output, expected);
    };
    CHECK(queue.update_tail(0, true, error));
    compute(true, 1);
    CHECK(queue.update_tail(0, false, error));
    req.explicit_heap_offset = page;
    CHECK(queue.update(&req, 1, error));
    compute(false, 2);
    uint8_t expected = 2;
    for (unsigned i = 0; i < 32; ++i) {
        const uint64_t next = (2 - (i & 1)) * page;
        const uint8_t pattern = uint8_t(0x40 + i);
        std::memset(input->cpu, pattern, page);
        std::memset(prior->cpu, 0, page);
        CHECK(queue.submit(Engine::Sdma, [&](const auto &table, const NativeSubmitOptions &opts,
                                            uint64_t &ticket, std::string &err) {
            auto result = runner.run_sdma_copies_async({
                {table.virtual_va_base(), prior->gpu_va, page},
                {input->gpu_va, heap->gpu_va + next, page}}, opts.timeout_ns, ticket);
            err = result.error;
            return result.ok && result.is_sdma && ticket != 0;
        }, error));
        req.explicit_heap_offset = next;
        CHECK(queue.update(&req, 1, error));
        verify(*prior, expected);
        compute(false, pattern);
        expected = pattern;
    }
    std::printf("PASS page=%llu SDMA->REPLACE->UMQ rounds=32 old and new contents verified\n",
                (unsigned long long)page);
#else
    unsigned edits = 0;
    CHECK(vm->init_with_backend(desc, 0x100000000ull, 7, 8 * page, [&](const NativeVmVaOp &) {
        ++edits;
        return 0;
    }, error));
    bool timeout = true;
    Engine expected = Engine::Sdma;
    unsigned waits = 0;
    bool unknown = false, idle = false;
    NativeSparseQueue queue(std::move(vm), [&](Engine engine, uint64_t ticket, std::string &) {
        CHECK(engine == expected);
        if (unknown) {
            CHECK(ticket == 0);
            return idle;
        }
        CHECK(ticket == 37);
        ++waits;
        return !timeout;
    });
    CHECK(queue.update(&req, 1, error));
    auto use = [](const auto &, const NativeSubmitOptions &opts, uint64_t &ticket, std::string &) {
        ticket = 37;
        return !opts.skip_start_barrier && !opts.skip_end_host_barrier;
    };
    CHECK(queue.submit(Engine::Sdma, use, error));
    const auto initial = edits;
    req.explicit_heap_offset = page;
    CHECK(!queue.update(&req, 1, error) && !queue.update_tail(0, true, error));
    CHECK(!queue.submit(Engine::Compute, use, error) && !queue.close(error));
    CHECK(edits == initial && waits == 4);
    timeout = false;
    CHECK(queue.update(&req, 1, error) && waits == 5 && edits == initial + 1);
    expected = Engine::Compute;
    CHECK(queue.submit(Engine::Compute, use, error));
    CHECK(queue.update_tail(0, true, error) && waits == 6);
    CHECK(queue.update_tail(0, false, error));
    CHECK(!queue.submit(Engine::Compute, [](const auto &, const auto &, uint64_t &ticket, std::string &) {
        ticket = 37;
        return false;
    }, error));
    CHECK(queue.drain(error) && waits == 7);
    // A synchronous submission may time out after commit without exposing a sequence.
    const auto before = edits;
    unknown = true;
    CHECK(!queue.submit(Engine::Compute, [](const auto &, const auto &, uint64_t &ticket, std::string &) {
        ticket = 0;
        return false;
    }, error));
    CHECK(!queue.drain(error) && !queue.update(&req, 1, error));
    CHECK(!queue.update_tail(0, true, error) && !queue.submit(Engine::Sdma, use, error));
    CHECK(!queue.close(error) && edits == before);
    idle = true;
    CHECK(queue.drain(error));
    unknown = false;
    std::puts("PASS unknown completion blocks reuse until independent idle confirmation");
    std::printf("PASS page=%llu timeout, retry, tail, failed submit retirement\n", (unsigned long long)page);
#endif
    req.mode = SparseMapMode::Unmap;
    req.use_explicit_heap_offset = false;
    CHECK(queue.update(&req, 1, error));
    req.origin_y = UINT32_MAX;
    CHECK(!queue.update(&req, 1, error));
    CHECK(queue.close(error) && queue.close(error));
    CHECK(!queue.update(&req, 1, error));
}

int main() {
    exercise(SparsePageSize::Size16KiB, 16384);
    exercise(SparsePageSize::Size64KiB, 65536);
}
