// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// test-render-linking.m: live check of how render stages are linked together.
//   * fragment inputs follow the producer's names, whatever their order, and may skip some
//   * function constants reach the vertex, fragment and mesh stages
//   * a linked function keeps its own function constants
//
// Build: clang -arch x86_64 -fobjc-arc -O2 -framework Foundation -framework Metal test-render-linking.m
// Run:   test-render-linking /path/to/GarnetMetal.bundle | --reference
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>

static NSString *const kSource = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"constant float vertexRed [[function_constant(0)]];\n"
"constant float4 fragmentTint [[function_constant(1)]];\n"
"constant bool unset [[function_constant(2)]];\n"
"constant bool hasUnset = is_function_constant_defined(unset);\n"
"constant float linkedBlue [[function_constant(3)]];\n"
"struct VOut { float4 pos [[position]]; float4 red; float2 green; float blue; };\n"
"static VOut corner(uint vid) {\n"
"  VOut o; o.pos = float4(vid == 1 ? 3 : -1, vid == 2 ? 3 : -1, 0, 1);\n"
"  o.red = float4(0.25, 0, 0, 0); o.green = float2(0, 0.5); o.blue = 0.75; return o; }\n"
"vertex VOut vs(uint vid [[vertex_id]]) { return corner(vid); }\n"
"struct Reordered { float blue; float4 red; float2 green; };\n"
"fragment float4 fs_reordered(Reordered in [[stage_in]]) { return float4(in.red.x, in.green.y, in.blue, 1); }\n"
"struct Skipped { float blue; };\n"
"fragment float4 fs_skipped(Skipped in [[stage_in]]) { return float4(0, 0, in.blue, 1); }\n"
"vertex VOut vs_constant(uint vid [[vertex_id]]) { VOut o = corner(vid); o.red.x = vertexRed; return o; }\n"
"fragment float4 fs_constant(VOut in [[stage_in]]) {\n"
"  return float4(in.red.x, fragmentTint.y, hasUnset ? 1.0 : fragmentTint.z, 1); }\n"
"[[visible]] float4 linked_blue(float4 c) { return float4(c.xy, linkedBlue, 1); }\n"
"fragment float4 fs_linked(VOut in [[stage_in]]) { return linked_blue(float4(in.red.x, in.green.y, 0, 1)); }\n"
"using Mesh = metal::mesh<VOut, void, 3, 1, topology::triangle>;\n"
"[[mesh]] void ms_constant(Mesh out, uint tid [[thread_index_in_threadgroup]]) {\n"
"  if (tid) return;\n"
"  for (uint i = 0; i < 3; ++i) { VOut o = corner(i); o.red.x = vertexRed; out.set_vertex(i, o); out.set_index(i, i); }\n"
"  out.set_primitive_count(1); }\n";

static int gFailed;

static void check(BOOL ok, NSString *what) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", what.UTF8String);
    if (!ok) gFailed++;
}

static id<MTLDevice> openDevice(const char *path) {
    if (!strcmp(path, "--reference")) return MTLCreateSystemDefaultDevice();
    setenv("RDNA4M_ALLOW", "1", 1);
    setenv("RDNA4M_TEST_INPROC", "1", 1);
    if (![[NSBundle bundleWithPath:@(path)] loadAndReturnError:NULL]) return nil;
    void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
    void *(*matching)(const char *) = dlsym(iokit, "IOServiceMatching");
    uint32_t (*service)(uint32_t, void *) = dlsym(iokit, "IOServiceGetMatchingService");
    id dev = [objc_getClass("GarnetDevice") alloc];
    return ((id (*)(id, SEL, uint32_t))objc_msgSend)(
        dev, sel_registerName("initWithAcceleratorPort:"), service(0, matching("GarnetAccelerator")));
}

static id<MTLFunction> function(id<MTLLibrary> lib, NSString *name, BOOL specialized) {
    if (!specialized) return [lib newFunctionWithName:name];
    MTLFunctionConstantValues *values = [MTLFunctionConstantValues new];
    const float red = 0.5f, blue = 0.875f, tint[4] = {0, 0.375f, 0.625f, 0};
    [values setConstantValue:&red type:MTLDataTypeFloat atIndex:0];
    [values setConstantValue:tint type:MTLDataTypeFloat4 atIndex:1];
    [values setConstantValue:&blue type:MTLDataTypeFloat atIndex:3];
    NSError *err = nil;
    id<MTLFunction> fn = [lib newFunctionWithName:name constantValues:values error:&err];
    if (!fn) fprintf(stderr, "%s: %s\n", name.UTF8String, err.description.UTF8String);
    return fn;
}

static void drawAndCheck(id<MTLDevice> dev, id<MTLRenderPipelineState> pso, BOOL mesh, NSError *err,
                         const int want[3], NSString *what) {
    if (!pso) {
        check(NO, [NSString stringWithFormat:@"%@: pipeline: %@", what, err]);
        return;
    }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:64 height:64 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
    id<MTLBuffer> out = [dev newBufferWithLength:64 * 64 * 4 options:MTLResourceStorageModeShared];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = rt;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
    [enc setRenderPipelineState:pso];
    const MTLSize one = MTLSizeMake(1, 1, 1);
    if (mesh)
        [enc drawMeshThreadgroups:one threadsPerObjectThreadgroup:one threadsPerMeshThreadgroup:one];
    else
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(64, 64, 1) toBuffer:out destinationOffset:0
     destinationBytesPerRow:256 destinationBytesPerImage:64 * 256];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    const uint8_t *px = (const uint8_t *)out.contents + 4 * (32 * 64 + 32);
    BOOL ok = cb.status == MTLCommandBufferStatusCompleted;
    for (int i = 0; i < 3; ++i) ok = ok && abs(px[i] - want[i]) <= 1;
    check(ok, [NSString stringWithFormat:@"%@: got %u,%u,%u want %d,%d,%d%@", what, px[0], px[1], px[2],
                                         want[0], want[1], want[2],
                                         cb.error ? [@" " stringByAppendingString:cb.error.description] : @""]);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 2) return 2;
        id<MTLDevice> dev = openDevice(argv[1]);
        if (!dev) { fprintf(stderr, "no device\n"); return 1; }
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kSource options:nil error:&err];
        if (!lib) { fprintf(stderr, "library: %s\n", err.description.UTF8String); return 1; }

        const struct { const char *what, *vs, *fs; int want[3]; } cases[] = {
            {"reordered inputs", "vs", "fs_reordered", {64, 128, 191}},
            {"skipped inputs", "vs", "fs_skipped", {0, 0, 191}},
            {"vertex and fragment constants", "vs_constant", "fs_constant", {128, 96, 159}},
            {"linked function constant", "vs", "fs_linked", {64, 128, 223}},
        };
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
            const BOOL constants = i == 2;
            MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
            d.vertexFunction = function(lib, @(cases[i].vs), constants);
            d.fragmentFunction = function(lib, @(cases[i].fs), constants);
            d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            if (i == 3) {
                d.fragmentLinkedFunctions = [MTLLinkedFunctions new];
                d.fragmentLinkedFunctions.privateFunctions = @[ function(lib, @"linked_blue", YES) ];
            }
            err = nil;
            id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:d error:&err];
            drawAndCheck(dev, pso, NO, err, cases[i].want, @(cases[i].what));
        }
        MTLMeshRenderPipelineDescriptor *m = [MTLMeshRenderPipelineDescriptor new];
        m.meshFunction = function(lib, @"ms_constant", YES);
        m.fragmentFunction = function(lib, @"fs_constant", YES);
        m.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithMeshDescriptor:m options:0 reflection:nil error:&err];
        const int want[3] = {128, 96, 159};
        drawAndCheck(dev, pso, YES, err, want, @"mesh and fragment constants");
        printf("RENDER_LINKING_%s failed=%d\n", gFailed ? "FAIL" : "PASS", gFailed);
    }
    return gFailed ? 1 : 0;
}
