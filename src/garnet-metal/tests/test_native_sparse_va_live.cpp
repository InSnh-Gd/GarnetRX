// SPDX-License-Identifier: MIT
#include "gm_native_compute_runner.h"
#include "gm_native_sparse_prt.h"
#include <cstdio>
#include <cstdlib>
using namespace gm::native;
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"FAIL line %d: %s %s\n",__LINE__,#x,error.c_str()); exit(1); } } while(0)
int main() {
    std::string error;
    NativeComputeRunner r;
    CHECK(!r.reserve_sparse_va(65536, error));
    CHECK(r.init(error));
    for (uint64_t bad : {0ull, 16384ull, 65535ull, 65537ull, 1ull << 47, ~65535ull})
        CHECK(!r.reserve_sparse_va(bad, error));
    for (auto page : {SparsePageSize::Size16KiB, SparsePageSize::Size64KiB}) {
        SparseTextureDesc d{};
        d.page_size=page; d.width=d.height=512; d.mipmap_levels=8;
        SparseTextureLayout l;
        CHECK(compute_sparse_texture_layout(d,l,&error)==SparsePrtStatus::Ok);
        CHECK(l.tail_size_in_bytes && l.total_virtual_bytes>=l.tail_offset_in_slice+l.tail_size_in_bytes);
        auto a=r.reserve_sparse_va(l.total_virtual_bytes,error);
        CHECK(a && a->gpu_va && !(a->gpu_va % 65536) && a->size==l.total_virtual_bytes);
        auto b=r.reserve_sparse_va(l.total_virtual_bytes,error);
        CHECK(b && (b->gpu_va>=a->gpu_va+a->size || a->gpu_va>=b->gpu_va+b->size));
        auto base=a->gpu_va;
        a.reset();
        for(int i=0;i<256;i++){
            auto slot=r.reserve_sparse_va(l.total_virtual_bytes,error);
            CHECK(slot && slot->gpu_va==base);
        }
        printf("page=%u bytes=%llu tail=%llu reuse=256\n",l.page_size_bytes,
               (unsigned long long)b->size,(unsigned long long)l.tail_size_in_bytes);
    }
    auto last=r.reserve_sparse_va(65536,error);
    CHECK(last);
    r.shutdown();
    last.reset();
    puts("PASS sparse VA lifetime");
}
