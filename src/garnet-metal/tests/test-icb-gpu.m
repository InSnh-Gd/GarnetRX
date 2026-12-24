/*
 * test-icb-gpu.m - Live macOS Metal fixture validating GPU-encoded render & compute
 * MTLIndirectCommandBuffer execution across sub-ranges and inherit-pipeline modes.
 */
#import "gm_live_fixture.h"
#import <objc/message.h>
#import <objc/runtime.h>
#include <stdio.h>

static NSString *const kIcbGpuSrc =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
    @"struct RenderArgs { command_buffer icb [[id(0)]]; render_pipeline_state pso [[id(1)]]; };\n"
    @"struct ComputeArgs { command_buffer icb [[id(0)]]; compute_pipeline_state pso [[id(1)]]; };\n"
    @"vertex float4 vs_icb(uint vid [[vertex_id]], device const float4 *verts [[buffer(0)]]) {\n"
    @"    return verts[vid];\n"
    @"}\n"
    @"fragment float4 fs_icb(device const uint *color [[buffer(0)]]) {\n"
    @"    uint c = color[0];\n"
    @"    return float4(c & 0xffu, (c >> 8) & 0xffu, (c >> 16) & 0xffu, 255u) / 255.0f;\n"
    @"}\n"
    @"kernel void encode_render_icb(device RenderArgs &args [[buffer(0)]],\n"
    @"                              device const float4 *verts [[buffer(1)]],\n"
    @"                              device const uint *colors [[buffer(2)]],\n"
    @"                              device const ushort *indices [[buffer(3)]],\n"
    @"                              uint gid [[thread_position_in_grid]]) {\n"
    @"    render_command cmd(args.icb, gid);\n"
    @"    cmd.set_render_pipeline_state(args.pso);\n"
    @"    cmd.set_vertex_buffer(verts, 0);\n"
    @"    cmd.set_fragment_buffer(colors + gid, 0);\n"
    @"    if (gid == 2) cmd.draw_indexed_primitives(primitive_type::triangle, 3u, indices, 1u, 0, 0u);\n"
    @"    else cmd.draw_primitives(primitive_type::triangle, 0, 3, 1, 0);\n"
    @"}\n"
    @"kernel void cs_icb_worker(device uint *out [[buffer(0)]], constant uint &tag [[buffer(1)]],\n"
    @"                          uint tid [[thread_position_in_grid]]) {\n"
    @"    out[tid] = tag + tid;\n"
    @"}\n"
    @"kernel void encode_compute_icb(device ComputeArgs &args [[buffer(0)]],\n"
    @"                               device uint *out [[buffer(1)]],\n"
    @"                               device const uint *tags [[buffer(2)]],\n"
    @"                               uint gid [[thread_position_in_grid]]) {\n"
    @"    compute_command cmd(args.icb, gid);\n"
    @"    cmd.set_compute_pipeline_state(args.pso);\n"
    @"    cmd.set_kernel_buffer(out + gid * 4, 0);\n"
    @"    cmd.set_kernel_buffer(tags + gid, 1);\n"
    @"    cmd.concurrent_dispatch_threadgroups(uint3(1,1,1), uint3(4,1,1));\n"
    @"}\n";

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        id<MTLDevice> dev = nil;
        if (argc == 2) { /* a Metal bundle to test instead of the installed device */
            if (![[NSBundle bundleWithPath:@(argv[1])] load]) return 1;
            dev = [[NSClassFromString(@"GarnetDevice") alloc] init];
            if ([(id)dev respondsToSelector:sel_registerName("initLimits")])
                ((void (*)(id, SEL))objc_msgSend)(dev, sel_registerName("initLimits"));
        } else {
            dev = gm_live_device();
        }
        if (!dev) return 1;
        id<MTLCommandQueue> q = [dev newCommandQueue];
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kIcbGpuSrc options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "ICB_GPU_FAIL lib=%s\n", err.localizedDescription.UTF8String);
            return 1;
        }

        /* 1. Render ICB encoded by GPU compute kernel, executed on sub-range [1, 1]. */
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_icb"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_icb"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.supportIndirectCommandBuffers = YES;
        id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        id<MTLFunction> encRfn = [lib newFunctionWithName:@"encode_render_icb"];
        id<MTLComputePipelineState> encRpso = [dev newComputePipelineStateWithFunction:encRfn error:&err];
        if (rpso && !rpso.gpuResourceID._impl) {
            fprintf(stderr, "ICB_GPU_FAIL no pipeline gpuResourceID\n"); return 1;
        }
        if (!rpso || !encRpso) return 1;

        MTLIndirectCommandBufferDescriptor *ricbd = [MTLIndirectCommandBufferDescriptor new];
        ricbd.commandTypes = MTLIndirectCommandTypeDraw | MTLIndirectCommandTypeDrawIndexed;
        ricbd.inheritBuffers = NO;
        ricbd.inheritPipelineState = NO;
        ricbd.maxVertexBufferBindCount = 2;
        ricbd.maxFragmentBufferBindCount = 2;
        id<MTLIndirectCommandBuffer> ricb = [dev newIndirectCommandBufferWithDescriptor:ricbd maxCommandCount:4 options:MTLResourceStorageModePrivate];

        const float verts[12] = { -1, -1, 0, 1, 3, -1, 0, 1, -1, 3, 0, 1 };
        const uint32_t colors[4] = { 0x00102030u, 0x004080C0u, 0x00112233u, 0x00AABBCCu };
        id<MTLBuffer> vbuf = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> cbuf = [dev newBufferWithBytes:colors length:sizeof(colors) options:MTLResourceStorageModeShared];
        id<MTLArgumentEncoder> rarg = [encRfn newArgumentEncoderWithBufferIndex:0];
        id<MTLBuffer> rargBuf = [dev newBufferWithLength:rarg.encodedLength options:MTLResourceStorageModeShared];
        [rarg setArgumentBuffer:rargBuf offset:0];
        [rarg setIndirectCommandBuffer:ricb atIndex:0];
        [rarg setRenderPipelineState:rpso atIndex:1];

        id<MTLTexture> rt = gm_live_rt2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, 1);
        id<MTLBuffer> rb = [dev newBufferWithLength:256 * 16 options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:encRpso];
        [ce setBuffer:rargBuf offset:0 atIndex:0];
        [ce setBuffer:vbuf offset:0 atIndex:1];
        [ce setBuffer:cbuf offset:0 atIndex:2];
        const uint16_t indices[3] = { 0, 1, 2 };
        id<MTLBuffer> ibuf = [dev newBufferWithBytes:indices length:sizeof(indices) options:MTLResourceStorageModeShared];
        [ce setBuffer:ibuf offset:0 atIndex:3];
        [ce useResource:ricb usage:MTLResourceUsageWrite];
        [ce dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = gm_live_color_pass(rt, MTLClearColorMake(0, 0, 0, 0), nil);
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re useResource:vbuf usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [re useResource:cbuf usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [re useResource:ibuf usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [re executeCommandsInBuffer:ricb withRange:NSMakeRange(1, 1)];
        [re endEncoding];

        gm_live_encode_readback(cb, rt, 0, 16, 16, rb, 256);
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted || cb.error) return 1;

        const uint8_t *px = (const uint8_t *)rb.contents + 4 * 256 + 4 * 4;
        if (px[0] != 0xC0u || px[1] != 0x80u || px[2] != 0x40u) {
            fprintf(stderr, "ICB_GPU_FAIL render px=(%u,%u,%u)\n", px[0], px[1], px[2]);
            return 1;
        }

        /* Command 2 is an indexed draw; its range comes from GPU memory. */
        const uint32_t range[2] = { 2u, 1u };
        id<MTLBuffer> rangeBuf = [dev newBufferWithBytes:range length:sizeof(range) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cbi = [q commandBuffer];
        id<MTLRenderCommandEncoder> rei = [cbi renderCommandEncoderWithDescriptor:gm_live_color_pass(rt, MTLClearColorMake(0, 0, 0, 0), nil)];
        [rei useResource:vbuf usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [rei useResource:cbuf usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [rei useResource:ibuf usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [rei executeCommandsInBuffer:ricb indirectBuffer:rangeBuf indirectBufferOffset:0];
        [rei endEncoding];
        gm_live_encode_readback(cbi, rt, 0, 16, 16, rb, 256);
        [cbi commit];
        [cbi waitUntilCompleted];
        if (cbi.status != MTLCommandBufferStatusCompleted || cbi.error) return 1;
        if (px[0] != 0x33u || px[1] != 0x22u || px[2] != 0x11u) {
            fprintf(stderr, "ICB_GPU_FAIL indexed px=(%u,%u,%u)\n", px[0], px[1], px[2]);
            return 1;
        }

        /* 2. Compute ICB encoded by GPU kernel. */
        MTLComputePipelineDescriptor *cpd = [MTLComputePipelineDescriptor new];
        cpd.computeFunction = [lib newFunctionWithName:@"cs_icb_worker"];
        cpd.supportIndirectCommandBuffers = YES;
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithDescriptor:cpd options:0 reflection:nil error:&err];
        id<MTLFunction> encCfn = [lib newFunctionWithName:@"encode_compute_icb"];
        id<MTLComputePipelineState> encCpso = [dev newComputePipelineStateWithFunction:encCfn error:&err];
        if (!cpso || !encCpso) return 1;

        MTLIndirectCommandBufferDescriptor *cicbd = [MTLIndirectCommandBufferDescriptor new];
        cicbd.commandTypes = MTLIndirectCommandTypeConcurrentDispatch;
        cicbd.inheritBuffers = NO;
        cicbd.inheritPipelineState = NO;
        cicbd.maxKernelBufferBindCount = 4;
        id<MTLIndirectCommandBuffer> cicb = [dev newIndirectCommandBufferWithDescriptor:cicbd maxCommandCount:4 options:MTLResourceStorageModePrivate];
        id<MTLBuffer> outBuf = [dev newBufferWithLength:16 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(outBuf.contents, 0, 16 * sizeof(uint32_t));
        const uint32_t tags[4] = { 10u, 20u, 30u, 40u };
        id<MTLBuffer> tagBuf = [dev newBufferWithBytes:tags length:sizeof(tags) options:MTLResourceStorageModeShared];
        id<MTLArgumentEncoder> carg = [encCfn newArgumentEncoderWithBufferIndex:0];
        id<MTLBuffer> cargBuf = [dev newBufferWithLength:carg.encodedLength options:MTLResourceStorageModeShared];
        [carg setArgumentBuffer:cargBuf offset:0];
        [carg setIndirectCommandBuffer:cicb atIndex:0];
        [carg setComputePipelineState:cpso atIndex:1];

        id<MTLCommandBuffer> cb2 = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce2 = [cb2 computeCommandEncoder];
        [ce2 setComputePipelineState:encCpso];
        [ce2 setBuffer:cargBuf offset:0 atIndex:0];
        [ce2 setBuffer:outBuf offset:0 atIndex:1];
        [ce2 setBuffer:tagBuf offset:0 atIndex:2];
        [ce2 useResource:cicb usage:MTLResourceUsageWrite];
        [ce2 dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
        [ce2 endEncoding];

        id<MTLComputeCommandEncoder> ce3 = [cb2 computeCommandEncoder];
        [ce3 useResource:outBuf usage:MTLResourceUsageWrite];
        [ce3 useResource:tagBuf usage:MTLResourceUsageRead];
        [ce3 executeCommandsInBuffer:cicb withRange:NSMakeRange(0, 4)];
        [ce3 endEncoding];
        [cb2 commit];
        [cb2 waitUntilCompleted];
        if (cb2.status != MTLCommandBufferStatusCompleted || cb2.error) return 1;

        const uint32_t *out = (const uint32_t *)outBuf.contents;
        for (uint32_t g = 0; g < 4u; ++g) {
            for (uint32_t lane = 0; lane < 4u; ++lane) {
                uint32_t exp = tags[g] + lane;
                if (out[g * 4u + lane] != exp) {
                    fprintf(stderr, "ICB_GPU_FAIL compute [%u] got=%u exp=%u\n", g * 4u + lane, out[g * 4u + lane], exp);
                    return 1;
                }
            }
        }
    }
    printf("ICB_GPU_PASS render=1 compute=1\n");
    return 0;
}
