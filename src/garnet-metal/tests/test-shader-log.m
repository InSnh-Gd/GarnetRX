// os_log in shaders: every stage and way to attach a log state, levels, a full buffer, message order.
//   clang -arch x86_64 -fobjc-arc -framework Foundation -framework Metal -o /tmp/t test-shader-log.m && /tmp/t GarnetMetal.bundle
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>

@interface NSObject (GarnetDevice)
+ (id)createDefaultDeviceWithError:(NSError **)error;
@end

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %d %s\n", __LINE__, #x); exit(1); } } while (0)

static NSString *const shaders = @
    "#include <metal_stdlib>\n#include <metal_logging>\nusing namespace metal;\n"
    "constant os_log named(\"com.example.sub\", \"cat\");\n"
    "kernel void every_type(device uint *out [[buffer(0)]], uint t [[thread_position_in_grid]]) {\n"
    "  os_log_default.log(\"plain %u%%\", t);\n"
    "  named.log_error(\"args %d %.3f %lu %5d|\", int(t) - 1, float(t) * 0.5f, ulong(t) << 33, 42);\n"
    "  named.log_debug(\"vector %v4hlf %v2d\", float4(t, 1, 2, 3), int2(-1, t));\n"
    "  named.log_info(\"small %hhu %hhd %hd %.2f %x\", uchar(200), char(-3), short(-300), half(1.5h), 0xBEEFu);\n"
    "  named.log_fault(\"fault\"); out[t] = t; }\n"
    "kernel void many(uint t [[thread_position_in_grid]]) { os_log_default.log(\"n %u\", t); }\n"
    "struct V { float4 p [[position]]; };\n"
    "vertex V vs(uint v [[vertex_id]]) { os_log_default.log(\"vertex %u\", v);\n"
    "  return {float4(v == 1 ? 3 : -1, v == 2 ? 3 : -1, 0, 1)}; }\n"
    "fragment float4 fs(V in [[stage_in]]) { os_log_default.log(\"pixel %d %d\", int(in.p.x), int(in.p.y)); return 1; }\n"
    "struct Out { float4 p [[position]]; };\n"
    "[[mesh]] void ms(mesh<Out, void, 3, 1, topology::triangle> m) { os_log_default.log(\"mesh\"); m.set_primitive_count(1);\n"
    "  for (uint v = 0; v < 3; ++v) { m.set_vertex(v, {float4(v == 1 ? 3 : -1, v == 2 ? 3 : -1, 0, 1)}); m.set_index(v, v); } }\n"
    "struct Payload { uint tag; };\n"
    "[[object]] void os(object_data Payload &pay [[payload]], mesh_grid_properties mgp, uint tid [[thread_position_in_grid]]) {\n"
    "  os_log_default.log(\"object %u\", tid); pay.tag = tid; mgp.set_threadgroups_per_grid(uint3(1, 1, 1)); }\n"
    "[[mesh]] void ms_obj(object_data const Payload &pay [[payload]], mesh<Out, void, 3, 1, topology::triangle> m) {\n"
    "  os_log_default.log(\"mesh_from_obj %u\", pay.tag); m.set_primitive_count(1);\n"
    "  for (uint v = 0; v < 3; ++v) { m.set_vertex(v, {float4(v == 1 ? 3 : -1, v == 2 ? 3 : -1, 0, 1)}); m.set_index(v, v); } }\n"
    "kernel void ts(uint2 tid [[thread_position_in_threadgroup]]) { if (tid.x == 0 && tid.y == 0) os_log_default.log(\"tile\"); }\n"
    "fragment float4 plain() { return 1; }\n"
    "struct Args { command_buffer commands [[id(0)]]; };\n"
    "kernel void encode(device Args &a [[buffer(0)]]) { compute_command k(a.commands, 0);\n"
    "  k.concurrent_dispatch_threads(uint3(4, 1, 1), uint3(4, 1, 1)); }\n";

static id<MTLDevice> device;
static id<MTLLibrary> library;

API_AVAILABLE(macos(15.0))
static id<MTLLogState> make_state(MTLLogLevel level, NSInteger bytes, NSMutableArray *messages) {
    MTLLogStateDescriptor *d = [MTLLogStateDescriptor new];
    d.level = level;
    d.bufferSize = bytes;
    NSError *error = nil;
    id<MTLLogState> state = [device newLogStateWithDescriptor:d error:&error];
    if (!state) fprintf(stderr, "%s\n", error.description.UTF8String);
    CHECK(state);
    [state addLogHandler:^(NSString *sub, NSString *cat, MTLLogLevel l, NSString *text) {
        @synchronized (messages) {
            [messages addObject:[NSString stringWithFormat:@"%@|%@|%ld|%@", sub, cat, (long)l, text]];
        }
    }];
    return state;
}

static void finish(id<MTLCommandBuffer> cb) {
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.error) fprintf(stderr, "%s\n", cb.error.description.UTF8String);
    CHECK(cb.status == MTLCommandBufferStatusCompleted);
}

static id<MTLComputePipelineState> kernel_named(NSString *name, BOOL icb) {
    MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
    d.computeFunction = [library newFunctionWithName:name];
    d.supportIndirectCommandBuffers = icb;
    NSError *error = nil;
    id<MTLComputePipelineState> p = [device newComputePipelineStateWithDescriptor:d options:0 reflection:nil error:&error];
    if (!p) fprintf(stderr, "%s: %s\n", name.UTF8String, error.description.UTF8String);
    CHECK(p);
    return p;
}

static NSArray *sorted(NSArray *a) { return [a sortedArrayUsingSelector:@selector(compare:)]; }

static void expect(NSMutableArray *got, NSArray *want, const char *what) {
    if (![sorted(got) isEqual:sorted(want)]) {
        fprintf(stderr, "FAIL %s\n got %s\nwant %s\n", what, sorted(got).description.UTF8String, sorted(want).description.UTF8String);
        exit(1);
    }
    [got removeAllObjects];
    printf("ok %s\n", what);
}

API_AVAILABLE(macos(26.0))
static void test_all(void) {
    NSError *error = nil;
    MTLCompileOptions *options = [MTLCompileOptions new];
    options.languageVersion = MTLLanguageVersion3_2;
    options.enableLogging = YES;
    library = [device newLibraryWithSource:shaders options:options error:&error];
    if (!library) fprintf(stderr, "%s\n", error.description.UTF8String);
    CHECK(library);

    MTLLogStateDescriptor *bad = [MTLLogStateDescriptor new];
    printf("descriptor default: level %ld size %ld\n", (long)bad.level, (long)bad.bufferSize);
    bad.bufferSize = 100;
    CHECK(![device newLogStateWithDescriptor:bad error:&error]);
    CHECK([error.domain isEqual:MTLLogStateErrorDomain] && error.code == MTLLogStateErrorInvalidSize);

    NSMutableArray *got = [NSMutableArray array];
    id<MTLLogState> all = make_state(MTLLogLevelDebug, 1 << 20, got);
    id<MTLCommandQueue> queue = [device newCommandQueue];
    MTLCommandBufferDescriptor *cbd = [MTLCommandBufferDescriptor new];
    id<MTLComputePipelineState> types = kernel_named(@"every_type", NO);
    id<MTLBuffer> out = [device newBufferWithLength:64 options:0];
    void (^run_types)(id<MTLCommandBuffer>) = ^(id<MTLCommandBuffer> cb) {
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:types];
        [e setBuffer:out offset:0 atIndex:0];
        [e dispatchThreads:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(2, 1, 1)];
        [e endEncoding];
    };
    NSMutableArray *want = [NSMutableArray array];
    for (int t = 0; t < 2; ++t)
        [want addObjectsFromArray:@[
            [NSString stringWithFormat:@"(null)|(null)|3|plain %d%%", t],
            [NSString stringWithFormat:@"com.example.sub|cat|4|args %d %.3f %llu    42|", t - 1, t * 0.5, (uint64_t)t << 33],
            [NSString stringWithFormat:@"com.example.sub|cat|1|vector %f,1.000000,2.000000,3.000000 -1,%d", (double)t, t],
            @"com.example.sub|cat|2|small 200 -3 -300 1.50 beef", @"com.example.sub|cat|5|fault"]];
    cbd.logState = all;
    __block NSUInteger seen = 0;
    id<MTLCommandBuffer> cb = [queue commandBufferWithDescriptor:cbd];
    run_types(cb);
    [cb addCompletedHandler:^(id<MTLCommandBuffer> b) { seen = got.count; }];
    finish(cb);
    CHECK(seen == want.count);
    expect(got, want, "kernel");

    cb = [queue commandBuffer];
    run_types(cb);
    finish(cb);
    expect(got, @[], "no log state");

    cbd.logState = make_state(MTLLogLevelError, 1024, got);
    cb = [queue commandBufferWithDescriptor:cbd];
    run_types(cb);
    finish(cb);
    expect(got, [want filteredArrayUsingPredicate:[NSPredicate predicateWithFormat:@"SELF CONTAINS '|4|' OR SELF CONTAINS '|5|'"]],
           "level");

    /* 1024 bytes hold 18 records of 56 bytes. */
    cbd.logState = make_state(MTLLogLevelDebug, 1024, got);
    for (int round = 0; round < 2; ++round) {
        cb = [queue commandBufferWithDescriptor:cbd];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:kernel_named(@"many", NO)];
        [e dispatchThreads:MTLSizeMake(5000, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [e endEncoding];
        finish(cb);
        CHECK(got.count == 19);
        CHECK([got.lastObject containsString:@"4982 messages dropped"]);
        [got removeAllObjects];
    }
    printf("ok full buffer\n");

    /* Many command buffers in flight, from the queue's state. */
    MTLCommandQueueDescriptor *qd = [MTLCommandQueueDescriptor new];
    qd.logState = all;
    id<MTLCommandQueue> logged = [device newCommandQueueWithDescriptor:qd];
    NSMutableArray *numbers = [NSMutableArray array], *buffers = [NSMutableArray array];
    for (int i = 0; i < 20; ++i) {
        cb = [logged commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:kernel_named(@"many", NO)];
        [e dispatchThreads:MTLSizeMake(100, 1, 1) threadsPerThreadgroup:MTLSizeMake(10, 1, 1)];
        [e endEncoding];
        [cb commit];
        [buffers addObject:cb];
        for (int t = 0; t < 100; ++t) [numbers addObject:[NSString stringWithFormat:@"(null)|(null)|3|n %d", t]];
    }
    for (cb in buffers) [cb waitUntilCompleted];
    expect(got, numbers, "queue state, 20 command buffers");

    /* Vertex, fragment and mesh stages. */
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:4 height:4 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> target = [device newTextureWithDescriptor:td];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    NSMutableArray *pixels = [NSMutableArray array];
    for (int i = 0; i < 16; ++i) [pixels addObject:[NSString stringWithFormat:@"(null)|(null)|3|pixel %d %d", i % 4, i / 4]];
    MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
    rd.vertexFunction = [library newFunctionWithName:@"vs"];
    rd.fragmentFunction = [library newFunctionWithName:@"fs"];
    rd.colorAttachments[0].pixelFormat = td.pixelFormat;
    rd.supportIndirectCommandBuffers = YES;
    id<MTLRenderPipelineState> draw = [device newRenderPipelineStateWithDescriptor:rd error:&error];
    if (!draw) fprintf(stderr, "%s\n", error.description.UTF8String);
    CHECK(draw);
    NSArray *drawn = [pixels arrayByAddingObjectsFromArray:@[@"(null)|(null)|3|vertex 0", @"(null)|(null)|3|vertex 1", @"(null)|(null)|3|vertex 2"]];
    cb = [logged commandBuffer];
    id<MTLRenderCommandEncoder> r = [cb renderCommandEncoderWithDescriptor:pass];
    [r setRenderPipelineState:draw];
    [r drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [r endEncoding];
    finish(cb);
    expect(got, drawn, "vertex and fragment");

    MTLMeshRenderPipelineDescriptor *md = [MTLMeshRenderPipelineDescriptor new];
    md.meshFunction = [library newFunctionWithName:@"ms"];
    md.fragmentFunction = [library newFunctionWithName:@"plain"];
    md.colorAttachments[0].pixelFormat = td.pixelFormat;
    id<MTLRenderPipelineState> mesh = [device newRenderPipelineStateWithMeshDescriptor:md options:0 reflection:nil error:&error];
    if (!mesh) fprintf(stderr, "%s\n", error.description.UTF8String);
    CHECK(mesh);
    cb = [logged commandBuffer];
    r = [cb renderCommandEncoderWithDescriptor:pass];
    [r setRenderPipelineState:mesh];
    [r drawMeshThreadgroups:MTLSizeMake(2, 1, 1) threadsPerObjectThreadgroup:MTLSizeMake(1, 1, 1) threadsPerMeshThreadgroup:MTLSizeMake(1, 1, 1)];
    [r endEncoding];
    finish(cb);
    expect(got, @[@"(null)|(null)|3|mesh", @"(null)|(null)|3|mesh"], "mesh");

    /* Object + mesh stage. */
    MTLMeshRenderPipelineDescriptor *omd = [MTLMeshRenderPipelineDescriptor new];
    omd.objectFunction = [library newFunctionWithName:@"os"];
    omd.meshFunction = [library newFunctionWithName:@"ms_obj"];
    omd.fragmentFunction = [library newFunctionWithName:@"plain"];
    omd.payloadMemoryLength = 16;
    omd.colorAttachments[0].pixelFormat = td.pixelFormat;
    id<MTLRenderPipelineState> objMesh = [device newRenderPipelineStateWithMeshDescriptor:omd options:0 reflection:nil error:&error];
    if (!objMesh) fprintf(stderr, "%s\n", error.description.UTF8String);
    CHECK(objMesh);
    cb = [logged commandBuffer];
    r = [cb renderCommandEncoderWithDescriptor:pass];
    [r setRenderPipelineState:objMesh];
    [r drawMeshThreadgroups:MTLSizeMake(2, 1, 1) threadsPerObjectThreadgroup:MTLSizeMake(1, 1, 1) threadsPerMeshThreadgroup:MTLSizeMake(1, 1, 1)];
    [r endEncoding];
    finish(cb);
    expect(got, @[@"(null)|(null)|3|object 0", @"(null)|(null)|3|object 1",
                  @"(null)|(null)|3|mesh_from_obj 0", @"(null)|(null)|3|mesh_from_obj 1"], "object and mesh");

    /* Tile stage. */
    MTLTileRenderPipelineDescriptor *tpd = [MTLTileRenderPipelineDescriptor new];
    tpd.tileFunction = [library newFunctionWithName:@"ts"];
    tpd.colorAttachments[0].pixelFormat = td.pixelFormat;
    tpd.threadgroupSizeMatchesTileSize = NO;
    id<MTLRenderPipelineState> tilePipe = [device newRenderPipelineStateWithTileDescriptor:tpd options:0 reflection:nil error:&error];
    if (!tilePipe) fprintf(stderr, "%s\n", error.description.UTF8String);
    CHECK(tilePipe);
    cb = [logged commandBuffer];
    r = [cb renderCommandEncoderWithDescriptor:pass];
    [r setRenderPipelineState:tilePipe];
    [r dispatchThreadsPerTile:MTLSizeMake(4, 4, 1)];
    [r endEncoding];
    finish(cb);
    expect(got, @[@"(null)|(null)|3|tile"], "tile");

    /* Parallel render command encoder (two child encoders). */
    cb = [logged commandBuffer];
    id<MTLParallelRenderCommandEncoder> pr = [cb parallelRenderCommandEncoderWithDescriptor:pass];
    CHECK(pr);
    id<MTLRenderCommandEncoder> r0 = [pr renderCommandEncoder];
    id<MTLRenderCommandEncoder> r1 = [pr renderCommandEncoder];
    [r0 setRenderPipelineState:draw];
    [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [r0 endEncoding];
    [r1 setRenderPipelineState:draw];
    [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [r1 endEncoding];
    [pr endEncoding];
    finish(cb);
    expect(got, [drawn arrayByAddingObjectsFromArray:drawn], "parallel render encoder");

    /* Dynamic library stage. */
    MTLCompileOptions *dynOpts = [MTLCompileOptions new];
    dynOpts.languageVersion = MTLLanguageVersion3_2;
    dynOpts.libraryType = MTLLibraryTypeDynamic;
    dynOpts.installName = @"@executable_path/libshaderlog_helper.dylib";
    dynOpts.enableLogging = YES;
    id<MTLLibrary> dynSrc = [device newLibraryWithSource:
        @"#include <metal_stdlib>\n#include <metal_logging>\nusing namespace metal;\n"
         "void dyn_emit(uint x) { os_log_default.log(\"dynlib %u\", x); }\n"
        options:dynOpts error:&error];
    if (!dynSrc) fprintf(stderr, "%s\n", error.description.UTF8String);
    CHECK(dynSrc);
    id<MTLDynamicLibrary> dynLib = [device newDynamicLibrary:dynSrc error:&error];
    if (!dynLib) fprintf(stderr, "%s\n", error.description.UTF8String);
    CHECK(dynLib);
    MTLCompileOptions *callOpts = [MTLCompileOptions new];
    callOpts.languageVersion = MTLLanguageVersion3_2;
    callOpts.libraries = @[ dynLib ];
    callOpts.enableLogging = YES;
    id<MTLLibrary> callLib = [device newLibraryWithSource:
        @"#include <metal_stdlib>\nusing namespace metal;\n"
         "extern void dyn_emit(uint x);\n"
         "kernel void call_dyn(uint t [[thread_position_in_grid]]) { dyn_emit(t); }\n"
        options:callOpts error:&error];
    if (!callLib) fprintf(stderr, "%s\n", error.description.UTF8String);
    CHECK(callLib);
    MTLComputePipelineDescriptor *dcpd = [MTLComputePipelineDescriptor new];
    dcpd.computeFunction = [callLib newFunctionWithName:@"call_dyn"];
    dcpd.preloadedLibraries = @[ dynLib ];
    id<MTLComputePipelineState> dynPipe = [device newComputePipelineStateWithDescriptor:dcpd options:0 reflection:nil error:&error];
    if (!dynPipe) fprintf(stderr, "%s\n", error.description.UTF8String);
    CHECK(dynPipe);
    cb = [logged commandBuffer];
    id<MTLComputeCommandEncoder> de = [cb computeCommandEncoder];
    [de setComputePipelineState:dynPipe];
    [de dispatchThreads:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(2, 1, 1)];
    [de endEncoding];
    finish(cb);
    expect(got, @[@"(null)|(null)|3|dynlib 0", @"(null)|(null)|3|dynlib 1"], "dynamic library");

    /* Indirect command buffers. */
    MTLIndirectCommandBufferDescriptor *id0 = [MTLIndirectCommandBufferDescriptor new];
    id0.commandTypes = MTLIndirectCommandTypeDraw;
    id0.inheritPipelineState = YES;
    id0.inheritBuffers = YES;
    id<MTLIndirectCommandBuffer> draws = [device newIndirectCommandBufferWithDescriptor:id0 maxCommandCount:1 options:0];
    [[draws indirectRenderCommandAtIndex:0] drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:0];
    cb = [logged commandBuffer];
    r = [cb renderCommandEncoderWithDescriptor:pass];
    [r setRenderPipelineState:draw];
    [r executeCommandsInBuffer:draws withRange:NSMakeRange(0, 1)];
    [r endEncoding];
    finish(cb);
    expect(got, drawn, "render ICB");

    id0.commandTypes = MTLIndirectCommandTypeConcurrentDispatchThreads;
    id<MTLIndirectCommandBuffer> dispatches = [device newIndirectCommandBufferWithDescriptor:id0 maxCommandCount:1 options:0];
    id<MTLComputePipelineState> many = kernel_named(@"many", YES);
    [[dispatches indirectComputeCommandAtIndex:0] concurrentDispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
    cb = [logged commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:many];
    [e executeCommandsInBuffer:dispatches withRange:NSMakeRange(0, 1)];
    [e endEncoding];
    finish(cb);
    expect(got, [numbers subarrayWithRange:NSMakeRange(0, 4)], "compute ICB");

    /* Metal 4 command buffers take the state as an option. */
    id<MTL4CommandQueue> queue4 = [device newMTL4CommandQueue];
    id<MTL4CommandBuffer> cb4 = [device newCommandBuffer];
    MTL4CommandBufferOptions *cbo = [MTL4CommandBufferOptions new];
    cbo.logState = all;
    [cb4 beginCommandBufferWithAllocator:[device newCommandAllocator] options:cbo];
    id<MTL4ComputeCommandEncoder> e4 = [cb4 computeCommandEncoder];
    [e4 setComputePipelineState:many];
    [e4 dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
    [e4 endEncoding];
    [cb4 endCommandBuffer];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    MTL4CommitOptions *commit = [MTL4CommitOptions new];
    [commit addFeedbackHandler:^(id<MTL4CommitFeedback> f) { if (f.error) fprintf(stderr, "%s\n", f.error.description.UTF8String); CHECK(!f.error); dispatch_semaphore_signal(done); }];
    [queue4 commit:&cb4 count:1 options:commit];
    CHECK(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
    expect(got, [numbers subarrayWithRange:NSMakeRange(0, 4)], "Metal 4");
}

int main(int argc, char **argv) {
    @autoreleasepool {
        CHECK(argc > 1);
        NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
        CHECK([bundle load]);
        NSError *error = nil;
        device = [bundle.principalClass createDefaultDeviceWithError:&error];
        CHECK(device);
        if (@available(macOS 26.0, *)) test_all();
        printf("PASS\n");
    }
    return 0;
}
