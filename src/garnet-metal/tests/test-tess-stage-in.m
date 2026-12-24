/*
 * test-tess-stage-in.m - [[stage_in]] of post-tessellation vertex functions:
 * patch_control_point<T> and per-patch members, fetched through the vertex
 * descriptor, with patch and control point index buffers, instancing, indirect
 * and indirect-command-buffer draws. Each draw must produce the same pixels as
 * a vertex function that reads the expected control points from plain buffers.
 * Usage: test-tess-stage-in [bundle [case [control-points]]]
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond, ...)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "TESS_STAGE_IN_FAIL " __VA_ARGS__);                                    \
            fputc('\n', stderr);                                                                   \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

static NSString *const kSrc =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
    @"struct CP { float2 p [[attribute(0)]]; float4 c [[attribute(2)]]; };\n"
    @"struct In { patch_control_point<CP> cp; float4 tint [[attribute(1)]]; };\n"
    @"struct Out { float4 pos [[position]]; float4 col; };\n"
    @"static Out tri(float2 a, float2 b, float2 c, float4 ca, float4 cb, float4 cc, float4 tint,\n"
    @"               float3 t, uint iid) {\n"
    @"    Out o; o.pos = float4(a * t.x + b * t.y + c * t.z + float2(0.0, -0.2) * float(iid), 0, 1);\n"
    @"    o.col = (ca * t.x + cb * t.y + cc * t.z) * tint; return o; }\n"
    @"static Out bil(float2 a, float2 b, float2 c, float2 d, float4 ca, float4 cb, float4 cc,\n"
    @"                float4 cd, float4 tint, float2 uv, uint iid) {\n"
    @"    Out o; float2 p = mix(mix(a, b, uv.x), mix(c, d, uv.x), uv.y);\n"
    @"    o.pos = float4(p + float2(0.0, -0.2) * float(iid), 0, 1);\n"
    @"    o.col = mix(mix(ca, cb, uv.x), mix(cc, cd, uv.x), uv.y) * tint; return o; }\n"
    @"[[patch(triangle, 3)]] vertex Out tri_in(In in [[stage_in]], float3 t [[position_in_patch]],\n"
    @"    uint iid [[instance_id]]) {\n"
    @"    return tri(in.cp[0].p, in.cp[1].p, in.cp[2].p, in.cp[0].c, in.cp[1].c, in.cp[2].c,\n"
    @"               in.tint, t, iid); }\n"
    @"[[patch(quad, 4)]] vertex Out quad_in(In in [[stage_in]], float2 uv [[position_in_patch]],\n"
    @"    uint iid [[instance_id]]) {\n"
    @"    return bil(in.cp[0].p, in.cp[1].p, in.cp[2].p, in.cp[3].p, in.cp[0].c, in.cp[1].c,\n"
    @"                in.cp[2].c, in.cp[3].c, in.tint, uv, iid); }\n"
    @"struct Raw { packed_float2 p; packed_float4 c; };\n"
    @"[[patch(triangle, 0)]] vertex Out tri_ref(float3 t [[position_in_patch]], uint pid [[patch_id]],\n"
    @"    device const Raw *v [[buffer(10)]],\n"
    @"    device const float4 *tint [[buffer(11)]], constant uint2 &k [[buffer(12)]]) {\n"
    @"    device const Raw *q = v + pid * 3;\n"
    @"    return tri(q[0].p, q[1].p, q[2].p, q[0].c, q[1].c, q[2].c, tint[k.y ? k.x : pid], t,\n"
    @"               k.x); }\n"
    @"[[patch(quad, 0)]] vertex Out quad_ref(float2 uv [[position_in_patch]], uint pid [[patch_id]],\n"
    @"    device const Raw *v [[buffer(10)]],\n"
    @"    device const float4 *tint [[buffer(11)]], constant uint2 &k [[buffer(12)]]) {\n"
    @"    device const Raw *q = v + pid * 4;\n"
    @"    return bil(q[0].p, q[1].p, q[2].p, q[3].p, q[0].c, q[1].c, q[2].c, q[3].c,\n"
    @"                tint[k.y ? k.x : pid], uv, k.x); }\n"
    @"fragment float4 fs(Out in [[stage_in]]) { return in.col; }\n";

typedef struct { float p[2]; float c[4]; } Raw;

static MTLTessellationFactorStepFunction gStep = MTLTessellationFactorStepFunctionPerPatch;

static id<MTLRenderPipelineState> make_pso(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *vs,
                                           BOOL stageIn, BOOL perInstanceTint,
                                           MTLTessellationControlPointIndexType indexType) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:vs];
    d.fragmentFunction = [lib newFunctionWithName:@"fs"];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    d.supportIndirectCommandBuffers = YES;
    d.tessellationFactorStepFunction = gStep;
    d.tessellationPartitionMode = MTLTessellationPartitionModeInteger;
    d.tessellationOutputWindingOrder = MTLWindingCounterClockwise;
    d.tessellationControlPointIndexType = indexType;
    d.maxTessellationFactor = 16;
    if (stageIn) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;
        vd.attributes[0].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatFloat4;
        vd.attributes[2].offset = 8;
        vd.attributes[2].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(Raw);
        vd.layouts[0].stepFunction = MTLVertexStepFunctionPerPatchControlPoint;
        vd.attributes[1].format = MTLVertexFormatFloat4;
        vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 16;
        vd.layouts[1].stepFunction = perInstanceTint ? MTLVertexStepFunctionPerInstance
                                                     : MTLVertexStepFunctionPerPatch;
        d.vertexDescriptor = vd;
    }
    NSError *error = nil;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:d error:&error];
    if (!pso) fprintf(stderr, "%s: %s\n", vs.UTF8String, error.localizedDescription.UTF8String);
    return pso;
}

enum { W = 64, PATCHES = 3 };

typedef void (^Draw)(id<MTLRenderCommandEncoder>);

static int render(id<MTLDevice> dev, id<MTLCommandQueue> q, Draw draw, uint8_t *pixels) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:W mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> target = [dev newTextureWithDescriptor:td];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
    draw(enc);
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    CHECK(cb.status == MTLCommandBufferStatusCompleted && !cb.error, "command buffer: %s",
          cb.error.localizedDescription.UTF8String ?: "");
    [target getBytes:pixels bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, W) mipmapLevel:0];
    return 0;
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        id<MTLDevice> dev = nil;
        const char *only = argc > 2 ? argv[2] : NULL;
        const NSUInteger onlyCps = argc > 3 ? strtoul(argv[3], NULL, 10) : 0;
        if (argc > 1) {
            CHECK([[NSBundle bundleWithPath:@(argv[1])] load], "bundle");
            dev = [[NSClassFromString(@"GarnetDevice") alloc] init];
            if ([(id)dev respondsToSelector:sel_registerName("initLimits")])
                ((void (*)(id, SEL))objc_msgSend)(dev, sel_registerName("initLimits"));
        } else {
            dev = MTLCreateSystemDefaultDevice();
        }
        CHECK(dev, "device");
        id<MTLCommandQueue> q = [dev newCommandQueue];
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kSrc options:nil error:&error];
        CHECK(lib, "library: %s", error.localizedDescription.UTF8String);
        const MTLResourceOptions shared = MTLResourceStorageModeShared;
        const uint16_t four = 0x4400u; /* 4.0 as half */
        uint16_t factors[6 * PATCHES];
        for (int i = 0; i < 6 * PATCHES; ++i) factors[i] = four;
        id<MTLBuffer> fb = [dev newBufferWithBytes:factors length:sizeof(factors) options:shared];
        const float tints[4][4] = {{1, 1, 1, 1}, {0.5f, 1, 1, 1}, {1, 0.5f, 1, 1}, {1, 1, 0.5f, 1}};
        /* Padded, so that a wrong instance index reads a visibly wrong tint. */
        id<MTLBuffer> tb = [dev newBufferWithLength:65536 options:shared];
        for (size_t i = 0; i < tb.length / 16; ++i) {
            const float wrong[4] = {0.25f, 0.25f, 0.25f, 1};
            memcpy((uint8_t *)tb.contents + i * 16, i < 4 ? tints[i] : wrong, 16);
        }

        int failures = 0, ran = 0;
        for (NSUInteger cps = 3; cps <= 4; ++cps) {
            if (onlyCps && cps != onlyCps) continue;
            /* PATCHES patches side by side, each with its own colours. */
            Raw source[PATCHES * 4];
            for (NSUInteger p = 0; p < PATCHES; ++p) {
                const float x = -0.95f + 0.65f * p;
                const float corner[4][2] = {{x, -0.6f}, {x + 0.55f, -0.6f}, {x, 0.6f + 0.1f * p},
                                            {x + 0.55f, 0.8f}};
                for (NSUInteger i = 0; i < cps; ++i) {
                    Raw r = {{corner[i][0], corner[i][1]},
                             {i == 0 ? 1 : 0.2f * p, i == 1 ? 1 : 0.3f, i == 2 ? 1 : 0.4f, 1}};
                    source[p * cps + i] = r;
                }
            }
            id<MTLBuffer> vb = [dev newBufferWithBytes:source length:sizeof(Raw) * PATCHES * cps
                                               options:shared];
            /* A vertex buffer the index buffers read back into the order above. */
            const NSUInteger total = PATCHES * cps;
            Raw shuffled[PATCHES * 4];
            uint16_t index16[PATCHES * 4];
            uint32_t index32[PATCHES * 4 + 1];
            index32[0] = 0x7fffffffu;
            for (NSUInteger i = 0; i < total; ++i) {
                const NSUInteger at = (i * 5 + 1) % total;
                shuffled[at] = source[i];
                index16[i] = (uint16_t)at;
                index32[1 + i] = (uint32_t)at;
            }
            id<MTLBuffer> svb = [dev newBufferWithBytes:shuffled length:sizeof(Raw) * total options:shared];
            id<MTLBuffer> ib16 = [dev newBufferWithBytes:index16 length:sizeof(uint16_t) * total options:shared];
            id<MTLBuffer> ib32 = [dev newBufferWithBytes:index32 length:sizeof(uint32_t) * (total + 1) options:shared];
            const uint32_t order[2] = {2, 0};
            id<MTLBuffer> pib = [dev newBufferWithBytes:order length:sizeof(order) options:shared];
            const uint32_t indirect[4] = {2 /* patches */, 1, 1 /* start */, 0};
            id<MTLBuffer> args = [dev newBufferWithBytes:indirect length:sizeof(indirect) options:shared];

            NSString *vsIn = cps == 3 ? @"tri_in" : @"quad_in";
            NSString *vsRef = cps == 3 ? @"tri_ref" : @"quad_ref";
            const MTLTessellationControlPointIndexType none = MTLTessellationControlPointIndexTypeNone;
            id<MTLRenderPipelineState> direct = make_pso(dev, lib, vsIn, YES, NO, none);
            id<MTLRenderPipelineState> instanced = make_pso(dev, lib, vsIn, YES, YES, none);
            id<MTLRenderPipelineState> idx16 = make_pso(dev, lib, vsIn, YES, NO,
                                                        MTLTessellationControlPointIndexTypeUInt16);
            id<MTLRenderPipelineState> idx32 = make_pso(dev, lib, vsIn, YES, NO,
                                                        MTLTessellationControlPointIndexTypeUInt32);
            id<MTLRenderPipelineState> ref = make_pso(dev, lib, vsRef, NO, NO, none);
            gStep = MTLTessellationFactorStepFunctionPerPatchAndPerInstance;
            id<MTLRenderPipelineState> perInstance = make_pso(dev, lib, vsIn, YES, YES, none);
            gStep = MTLTessellationFactorStepFunctionPerPatch;
            CHECK(direct && instanced && idx16 && idx32 && ref && perInstance, "pipelines cps=%lu",
                  (unsigned long)cps);
            /* Factors for two instances, followed within the allocation by factors the
             * draw must not reach: an unclamped draw would show more instances. */
            const NSUInteger factorRow = (cps == 3 ? 8 : 12) * PATCHES;
            id<MTLBuffer> short2 = [dev newBufferWithLength:2 * factorRow options:shared];
            for (NSUInteger i = 0; i < 4 * factorRow / 2; ++i) ((uint16_t *)short2.contents)[i] = four;
            const uint32_t manyArgs[4] = {PATCHES, 4 /* instances */, 0, 1 /* base instance */};
            id<MTLBuffer> many = [dev newBufferWithBytes:manyArgs length:sizeof(manyArgs) options:shared];

            /* The reference draws `n` patches whose data is given in draw order. */
            const Raw *from = source;
            const float (*tintOf)[4] = tints;
            Draw (^reference)(const NSUInteger *, NSUInteger, NSUInteger, NSUInteger) =
                ^Draw(const NSUInteger *patches, NSUInteger n, NSUInteger instances, NSUInteger baseInstance) {
                    Raw data[PATCHES * 4];
                    float tint[PATCHES][4];
                    for (NSUInteger p = 0; p < n; ++p) {
                        memcpy(&data[p * cps], &from[patches[p] * cps], sizeof(Raw) * cps);
                        memcpy(tint[p], tintOf[patches[p]], 16);
                    }
                    id<MTLBuffer> d = [dev newBufferWithBytes:data length:sizeof(Raw) * n * cps options:shared];
                    id<MTLBuffer> t = [dev newBufferWithBytes:tint length:16 * n options:shared];
                    return [^(id<MTLRenderCommandEncoder> e) {
                        [e setRenderPipelineState:ref];
                        [e setVertexBuffer:d offset:0 atIndex:10];
                        [e setVertexBuffer:instances > 1 ? tb : t offset:0 atIndex:11];
                        [e setTessellationFactorBuffer:fb offset:0 instanceStride:0];
                        /* One draw per instance, its number given as a constant: the
                         * reference does not depend on [[instance_id]]. */
                        for (NSUInteger i = 0; i < instances; ++i) {
                            const uint32_t k[2] = {instances > 1 ? (uint32_t)(baseInstance + i) : 0,
                                                   instances > 1};
                            [e setVertexBytes:k length:sizeof(k) atIndex:12];
                            [e drawPatches:0 patchStart:0 patchCount:n patchIndexBuffer:nil
                                patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
                        }
                    } copy];
                };
            void (^bind)(id<MTLRenderCommandEncoder>, id<MTLRenderPipelineState>, id<MTLBuffer>) =
                ^(id<MTLRenderCommandEncoder> e, id<MTLRenderPipelineState> pso, id<MTLBuffer> vertices) {
                    [e setRenderPipelineState:pso];
                    [e setVertexBuffer:vertices offset:0 atIndex:0];
                    [e setVertexBuffer:tb offset:0 atIndex:1];
                    [e setTessellationFactorBuffer:fb offset:0 instanceStride:0];
                };
            const NSUInteger tail[2] = {1, 2}, listed[2] = {2, 0}, all[3] = {0, 1, 2};

            MTLIndirectCommandBufferDescriptor *desc = [MTLIndirectCommandBufferDescriptor new];
            desc.commandTypes = MTLIndirectCommandTypeDrawPatches;
            desc.inheritBuffers = NO;
            desc.maxVertexBufferBindCount = 2;
            desc.maxFragmentBufferBindCount = 0;
            id<MTLIndirectCommandBuffer> icb =
                [dev newIndirectCommandBufferWithDescriptor:desc maxCommandCount:1 options:shared];
            id<MTLIndirectRenderCommand> cmd = [icb indirectRenderCommandAtIndex:0];
            [cmd setRenderPipelineState:direct];
            [cmd setVertexBuffer:vb offset:0 atIndex:0];
            [cmd setVertexBuffer:tb offset:0 atIndex:1];
            [cmd drawPatches:cps patchStart:1 patchCount:2 patchIndexBuffer:nil patchIndexBufferOffset:0
                instanceCount:1 baseInstance:0 tessellationFactorBuffer:fb
                tessellationFactorBufferOffset:0 tessellationFactorBufferInstanceStride:0];

            const uint32_t instancedArgs[4] = {1 /* patches */, 2, 0, 1 /* base instance */};
            id<MTLBuffer> iargs = [dev newBufferWithBytes:instancedArgs length:sizeof(instancedArgs)
                                                  options:shared];
            struct { const char *name; Draw want, got; } cases[] = {
                {"direct-patch-start", reference(tail, 2, 1, 0), ^(id<MTLRenderCommandEncoder> e) {
                    bind(e, direct, vb);
                    [e drawPatches:cps patchStart:1 patchCount:2 patchIndexBuffer:nil
                        patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
                }},
                {"patch-index-buffer", reference(listed, 2, 1, 0), ^(id<MTLRenderCommandEncoder> e) {
                    bind(e, direct, vb);
                    [e drawPatches:cps patchStart:0 patchCount:2 patchIndexBuffer:pib
                        patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
                }},
                {"control-point-index-u16", reference(all, 3, 1, 0), ^(id<MTLRenderCommandEncoder> e) {
                    bind(e, idx16, svb);
                    [e drawIndexedPatches:cps patchStart:0 patchCount:3 patchIndexBuffer:nil
                        patchIndexBufferOffset:0 controlPointIndexBuffer:ib16
                        controlPointIndexBufferOffset:0 instanceCount:1 baseInstance:0];
                }},
                {"control-point-index-u32-start", reference(tail, 2, 1, 0), ^(id<MTLRenderCommandEncoder> e) {
                    bind(e, idx32, svb);
                    [e drawIndexedPatches:cps patchStart:1 patchCount:2 patchIndexBuffer:nil
                        patchIndexBufferOffset:0 controlPointIndexBuffer:ib32
                        controlPointIndexBufferOffset:4 instanceCount:1 baseInstance:0];
                }},
                {"per-instance-member", reference(all, 1, 2, 1), ^(id<MTLRenderCommandEncoder> e) {
                    bind(e, instanced, vb);
                    [e drawPatches:cps patchStart:0 patchCount:1 patchIndexBuffer:nil
                        patchIndexBufferOffset:0 instanceCount:2 baseInstance:1];
                }},
                {"indirect", reference(tail, 2, 1, 0), ^(id<MTLRenderCommandEncoder> e) {
                    bind(e, direct, vb);
                    [e drawPatches:cps patchIndexBuffer:nil patchIndexBufferOffset:0 indirectBuffer:args
                        indirectBufferOffset:0];
                }},
                {"indirect-instanced", reference(all, 1, 2, 1), ^(id<MTLRenderCommandEncoder> e) {
                    bind(e, instanced, vb);
                    [e drawPatches:cps patchIndexBuffer:nil patchIndexBufferOffset:0 indirectBuffer:iargs
                        indirectBufferOffset:0];
                }},
                {"indirect-factor-clamp", reference(all, 3, 2, 1), ^(id<MTLRenderCommandEncoder> e) {
                    bind(e, perInstance, vb);
                    [e setTessellationFactorBuffer:short2 offset:0 instanceStride:factorRow];
                    [e drawPatches:cps patchIndexBuffer:nil patchIndexBufferOffset:0 indirectBuffer:many
                        indirectBufferOffset:0];
                }},
                {"indirect-command-buffer", reference(tail, 2, 1, 0), ^(id<MTLRenderCommandEncoder> e) {
                    [e useResource:vb usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
                    [e useResource:tb usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
                    [e useResource:fb usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
                    [e executeCommandsInBuffer:icb withRange:NSMakeRange(0, 1)];
                }},
            };
            for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
                if (only && strcmp(only, cases[i].name) != 0) continue;
                ++ran;
                static uint8_t want[W * W * 4], got[W * W * 4];
                if (render(dev, q, cases[i].want, want) || render(dev, q, cases[i].got, got)) return 1;
                int lit = 0, differ = 0;
                for (int px = 0; px < W * W; ++px) {
                    lit += want[px * 4] || want[px * 4 + 1] || want[px * 4 + 2];
                    differ += memcmp(&want[px * 4], &got[px * 4], 4) != 0;
                }
                const BOOL ok = lit > 100 && differ == 0;
                printf("%s cps=%lu %s lit=%d differ=%d\n", ok ? "PASS" : "FAIL", (unsigned long)cps,
                       cases[i].name, lit, differ);
                failures += !ok;
            }
        }
        CHECK(failures == 0 && ran > 0, "%d case(s) failed, %d ran", failures, ran);
    }
    printf("TESS_STAGE_IN_PASS\n");
    return 0;
}
