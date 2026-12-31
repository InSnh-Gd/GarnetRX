// dispatchThreads: with a grid that is not a whole number of threadgroups. The last threadgroup on
// an axis is smaller: its size, thread numbers and simdgroups are those of the threads it has.
// Large kernels are compiled once for every kind of dispatch, small ones once for each.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)

static NSString *const kSource = @"#include <metal_stdlib>\nusing namespace metal;\n"
    "struct R { packed_uint3 size, whole, local, grid; uint index, simd, lane, simds, whole_simds, quads,\n"
    "  live, sum, before, first, first_lane, quad_sum, all, group_sum; };\n"
    "#define ARGS device R *out [[buffer(0)]], uint3 gid [[thread_position_in_grid]], uint3 grid [[threads_per_grid]],\\\n"
    "  uint3 lid [[thread_position_in_threadgroup]], uint index [[thread_index_in_threadgroup]],\\\n"
    "  uint3 size [[threads_per_threadgroup]], uint3 whole [[dispatch_threads_per_threadgroup]],\\\n"
    "  uint simd [[simdgroup_index_in_threadgroup]], uint lane [[thread_index_in_simdgroup]],\\\n"
    "  uint simds [[simdgroups_per_threadgroup]], uint whole_simds [[dispatch_simdgroups_per_threadgroup]],\\\n"
    "  uint quads [[quadgroups_per_threadgroup]]\n"
    "#define FILL R r; r.size = size; r.whole = whole; r.local = lid; r.grid = gid; r.index = index; r.simd = simd;\\\n"
    "  r.lane = lane; r.simds = simds; r.whole_simds = whole_simds; r.quads = quads;\\\n"
    "  r.live = popcount(uint((simd_vote::vote_t)simd_active_threads_mask())); r.sum = simd_sum(1u);\\\n"
    "  r.before = simd_prefix_exclusive_sum(1u); r.first = simd_is_first();\\\n"
    "  r.first_lane = simd_broadcast_first(index); r.quad_sum = quad_sum(1u);\\\n"
    "  r.all = simd_all(index < size.x * size.y * size.z) + 2 * simd_any(lane == 0); r.group_sum = 0;\n"
    "kernel void plain(ARGS) { FILL LARGE out[(gid.z * grid.y + gid.y) * grid.x + gid.x] = r; }\n"
    "kernel void waits(ARGS, threadgroup uint *shared [[threadgroup(0)]]) {\n"
    "  shared[index] = index + 1; threadgroup_barrier(mem_flags::mem_threadgroup); FILL\n"
    "  for (uint i = 0; i < size.x * size.y * size.z; ++i) r.group_sum += shared[i];\n"
    "  threadgroup_barrier(mem_flags::mem_threadgroup); LARGE\n"
    "  out[(gid.z * grid.y + gid.y) * grid.x + gid.x] = r; }\n";

typedef struct {
    uint32_t size[3], whole[3], local[3], grid[3], index, simd, lane, simds, whole_simds, quads;
    uint32_t live, sum, before, first, first_lane, quad_sum, all, group_sum;
} Record;

/* Never runs, but makes the kernel large. */
static NSString *padding(void) {
    NSMutableString *s = [NSMutableString stringWithString:@"#define LARGE if (grid.x == 77777u) { float f = gid.x;"];
    for (int n = 0; n < 3000; ++n)
        [s appendFormat:@" f = fract(sin(f * %d.5) + float(r.lane * %du));", n, n + 3];
    [s appendString:@" r.sum = uint(f * 100.0f); }\n"];
    return s;
}

typedef enum { Threads, IndirectCommand, Groups, IndirectGroups } Call;

static uint32_t least(uint32_t a, uint32_t b) { return a < b ? a : b; }

static void run(id<MTLCommandQueue> queue, id<MTLComputePipelineState> p, bool waits, Call call,
                const uint32_t cut[3], const uint32_t whole[3]) {
    uint32_t grid[3], groups[3];
    for (int a = 0; a < 3; ++a) {
        groups[a] = (cut[a] + whole[a] - 1) / whole[a];
        grid[a] = call >= Groups ? groups[a] * whole[a] : cut[a];
    }
    const uint32_t threads = grid[0] * grid[1] * grid[2], spare = 1024;
    id<MTLBuffer> out = [queue.device newBufferWithLength:(threads + spare) * sizeof(Record)
                                                  options:MTLResourceStorageModeShared];
    memset(out.contents, 0xA5, out.length);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    const MTLSize threads_in_grid = MTLSizeMake(grid[0], grid[1], grid[2]);
    const MTLSize threads_in_group = MTLSizeMake(whole[0], whole[1], whole[2]);
    if (call == IndirectCommand) {
        MTLIndirectCommandBufferDescriptor *d = [MTLIndirectCommandBufferDescriptor new];
        d.commandTypes = MTLIndirectCommandTypeConcurrentDispatchThreads;
        d.inheritBuffers = d.inheritPipelineState = NO;
        d.maxKernelBufferBindCount = 1;
        d.maxKernelThreadgroupMemoryBindCount = 1;
        id<MTLIndirectCommandBuffer> icb = [queue.device newIndirectCommandBufferWithDescriptor:d maxCommandCount:1
                                                                                        options:MTLResourceStorageModeShared];
        id<MTLIndirectComputeCommand> c = [icb indirectComputeCommandAtIndex:0];
        [c setComputePipelineState:p];
        [c setKernelBuffer:out offset:0 atIndex:0];
        if (waits) [c setThreadgroupMemoryLength:4096 atIndex:0];
        [c concurrentDispatchThreads:threads_in_grid threadsPerThreadgroup:threads_in_group];
        [e useResource:out usage:MTLResourceUsageRead | MTLResourceUsageWrite];
        [e executeCommandsInBuffer:icb withRange:NSMakeRange(0, 1)];
    } else {
        [e setComputePipelineState:p];
        [e setBuffer:out offset:0 atIndex:0];
        if (waits) [e setThreadgroupMemoryLength:4096 atIndex:0];
        if (call == Threads)
            [e dispatchThreads:threads_in_grid threadsPerThreadgroup:threads_in_group];
        else if (call == Groups)
            [e dispatchThreadgroups:MTLSizeMake(groups[0], groups[1], groups[2]) threadsPerThreadgroup:threads_in_group];
        else
            [e dispatchThreadgroupsWithIndirectBuffer:[queue.device newBufferWithBytes:groups length:sizeof(groups)
                                                                               options:MTLResourceStorageModeShared]
                                 indirectBufferOffset:0
                                threadsPerThreadgroup:threads_in_group];
    }
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.error) printf("%s\n", cb.error.localizedDescription.UTF8String);
    CHECK(cb.status == MTLCommandBufferStatusCompleted && !cb.error);

    const Record *records = out.contents;
    const uint32_t whole_count = whole[0] * whole[1] * whole[2];
    for (uint32_t i = 0; i < threads; ++i) {
        Record want = {.grid = {i % grid[0], i / grid[0] % grid[1], i / grid[0] / grid[1]}};
        for (int a = 0; a < 3; ++a) {
            const uint32_t first = want.grid[a] / whole[a] * whole[a];
            want.whole[a] = whole[a];
            want.size[a] = least(whole[a], grid[a] - first);
            want.local[a] = want.grid[a] - first;
        }
        const uint32_t count = want.size[0] * want.size[1] * want.size[2];
        want.index = (want.local[2] * want.size[1] + want.local[1]) * want.size[0] + want.local[0];
        want.simd = want.index / 32;
        want.lane = want.index % 32;
        want.simds = (count + 31) / 32;
        want.whole_simds = (whole_count + 31) / 32;
        want.quads = (count + 3) / 4;
        want.live = want.sum = least(32, count - want.simd * 32);
        want.before = want.lane;
        want.first = want.lane == 0;
        want.first_lane = want.simd * 32;
        want.quad_sum = least(4, count - want.index / 4 * 4);
        want.all = 3;
        want.group_sum = waits ? count * (count + 1) / 2 : 0;
        if (memcmp(&want, &records[i], sizeof(want))) {
            printf("FAIL waits=%d call=%d grid=%u,%u,%u group=%u,%u,%u thread=%u\n", waits, call, grid[0], grid[1], grid[2],
                   whole[0], whole[1], whole[2], i);
            for (size_t w = 0; w < sizeof(want) / 4; ++w)
                if (((const uint32_t *)&want)[w] != ((const uint32_t *)&records[i])[w])
                    printf("  word %zu: %u, expected %u\n", w, ((const uint32_t *)&records[i])[w], ((const uint32_t *)&want)[w]);
            exit(1);
        }
    }
    for (size_t b = threads * sizeof(Record); b < out.length; ++b)
        CHECK(((const uint8_t *)out.contents)[b] == 0xA5);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc > 1) CHECK([[NSBundle bundleWithPath:@(argv[1])] load]);
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        CHECK(dev);
        NSError *error = nil;
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        static const uint32_t cases[][2][3] = {
            {{137, 1, 1}, {64, 1, 1}}, {{128, 1, 1}, {64, 1, 1}}, {{5, 1, 1}, {512, 1, 1}}, {{1000, 1, 1}, {512, 1, 1}},
            {{100, 37, 1}, {8, 8, 1}}, {{33, 3, 1}, {32, 2, 1}}, {{13, 9, 5}, {4, 4, 4}}, {{70, 50, 3}, {16, 8, 2}},
        };
        for (int large = 0; large < 2; ++large) {
            NSString *source = [(large ? padding() : @"#define LARGE\n") stringByAppendingString:kSource];
            id<MTLLibrary> lib = [dev newLibraryWithSource:source options:nil error:&error];
            if (!lib) printf("%s\n", error.localizedDescription.UTF8String);
            CHECK(lib);
            for (int mode = 0; mode < 4; ++mode) {
                const bool waits = mode & 1, commands = mode & 2;
                MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
                d.computeFunction = [lib newFunctionWithName:waits ? @"waits" : @"plain"];
                d.supportIndirectCommandBuffers = commands;
                id<MTLComputePipelineState> p = [dev newComputePipelineStateWithDescriptor:d options:0 reflection:nil error:&error];
                if (!p) printf("%s\n", error.localizedDescription.UTF8String);
                CHECK(p);
                for (Call call = Threads; call <= IndirectGroups; ++call)
                    for (size_t i = 0; commands == (call == IndirectCommand) && i < sizeof(cases) / sizeof(cases[0]); ++i)
                        run(queue, p, waits, call, cases[i][0], cases[i][1]);
            }
        }
        puts("PASS");
    }
    return 0;
}
