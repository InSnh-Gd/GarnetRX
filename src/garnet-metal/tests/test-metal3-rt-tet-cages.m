/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet contributors
 *
 * End-to-end macOS Metal 3/4 Tetrahedral Cages verification & benchmark fixture:
 *   1. Builds a watertight Freudenthal tetrahedral cage around a closed organic mesh
 *   2. Builds static per-cell Metal triangle micro-BLASes once
 *   3. Runs garnet_tet_update_instances (MSL 3.1+ compute) to populate a Private
 *      MTLAccelerationStructureInstanceDescriptor buffer directly on the GPU
 *   4. Builds a Flat TLAS (and probes optional Depth-2 nested MDLAS when supported)
 *   5. Traces primary rays via MSL intersector<triangle_data, instancing> and verifies
 *      pixel hit-distance parity against a ground-truth flat deformed Metal BLAS
 *
 * Build on macOS:
 *   make -C src/garnet-tet-cages BUILD="$TMPDIR/tet"
 *   bash src/garnet-metal/tests/run-metal-test.sh \
 *     --link-archive "$TMPDIR/tet/libgarnet_tet_cages.a" \
 *     metal3-rt-tet-cages "$TMPDIR/out" -- /path/to/GarnetMetal.bundle
 * Reference Metal:
 *   "$TMPDIR/out/test-metal3-rt-tet-cages" --reference
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include "../../garnet-tet-cages/garnet_tet_cages.h"

#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

@interface NSObject (GarnetTetCageAccelInit)
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
@end

/* Must match GarnetTetUpdateParams in src/garnet-tet-cages/garnet_tet_cages.metal. */
typedef struct {
    uint32_t cell_count;
    uint32_t vert_count;
    uint32_t use_rest_inv;
    uint32_t instance_options;
    uint32_t instance_mask;
    uint32_t ift_offset_base;
    uint32_t ift_offset_stride;
    uint32_t as_index_base;
    float plane_eps;
    float min_det;
    uint32_t user_id_base;
    uint32_t reserved;
} TetUpdateParams;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t reserved0;
    uint32_t reserved1;
} TraceParams;

typedef struct {
    float hit;
    float distance;
    float bary_u;
    float bary_v;
} TracePixel;

_Static_assert(sizeof(TetUpdateParams) == 48u, "TetUpdateParams layout mismatch");
_Static_assert(sizeof(garnet_tet_mtl_instance_t) == sizeof(MTLAccelerationStructureInstanceDescriptor),
               "garnet_tet_mtl_instance_t size mismatch with Metal SDK");

static void failf(const char *msg) __attribute__((noreturn));
static void failf(const char *msg) {
    fprintf(stderr, "METAL3_RT_TET_CAGES_FAIL %s\n", msg);
    _exit(1);
}

static void require(BOOL cond, const char *msg) {
    if (!cond) failf(msg);
}

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec * 1e-6;
}

static size_t align_up(size_t v, size_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

static id<MTLDevice> createGarnetDevice(Class cls) {
    if (geteuid() == 0 && (getenv("GARNET_ALLOW") || getenv("RDNA4M_ALLOW")))
        setenv("GARNET_TEST_INPROC", "1", 0);
    id<MTLDevice> dev = nil;
    void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
    if (iokit) {
        typedef void *(*io_matching_fn)(const char *);
        typedef uint32_t (*io_get_svc_fn)(uint32_t, void *);
        typedef int (*io_rel_fn)(uint32_t);
        io_matching_fn matchFn = (io_matching_fn)dlsym(iokit, "IOServiceMatching");
        io_get_svc_fn getSvcFn = (io_get_svc_fn)dlsym(iokit, "IOServiceGetMatchingService");
        io_rel_fn relFn = (io_rel_fn)dlsym(iokit, "IOObjectRelease");
        if (matchFn && getSvcFn) {
            void *matching = matchFn("GarnetAccelerator");
            uint32_t port = matching ? getSvcFn(0u, matching) : 0u;
            if (port) {
                if ([cls instancesRespondToSelector:@selector(initWithAcceleratorPort:)])
                    dev = [[cls alloc] initWithAcceleratorPort:port];
                if (relFn) relFn(port);
            }
        }
    }
    if (!dev) {
        dev = [[cls alloc] init];
        if (dev && [dev respondsToSelector:sel_registerName("initLimits")])
            ((void (*)(id, SEL))objc_msgSend)(dev, sel_registerName("initLimits"));
    }
    return dev;
}

static void finishOK(id<MTLCommandBuffer> cb, const char *tag) {
    require(cb != nil, tag);
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted || cb.error) {
        fprintf(stderr, "METAL3_RT_TET_CAGES_FAIL %s: status=%lu err=%s\n",
                tag, (unsigned long)cb.status, cb.error ? cb.error.description.UTF8String : "nil");
        _exit(1);
    }
}

static NSString *loadTetMetalSource(const char *overridePath) {
    NSMutableArray<NSString *> *candidates = [NSMutableArray array];
    if (overridePath) {
        [candidates addObject:[NSString stringWithUTF8String:overridePath]];
    } else {
        [candidates addObject:@"src/garnet-tet-cages/garnet_tet_cages.metal"];
        [candidates addObject:@"../../garnet-tet-cages/garnet_tet_cages.metal"];
        NSString *srcDir = [[NSString stringWithUTF8String:__FILE__] stringByDeletingLastPathComponent];
        [candidates addObject:[srcDir stringByAppendingPathComponent:@"../../garnet-tet-cages/garnet_tet_cages.metal"]];
    }
    for (NSString *path in candidates) {
        NSError *err = nil;
        NSString *src = [NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:&err];
        if (src) return src;
    }
    failf("could not locate src/garnet-tet-cages/garnet_tet_cages.metal (pass --shader PATH)");
}

static NSString *const kTraceShaderSource = @
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "using namespace metal::raytracing;\n"
    "\n"
    "struct TraceParams {\n"
    "    uint width;\n"
    "    uint height;\n"
    "    uint reserved0;\n"
    "    uint reserved1;\n"
    "};\n"
    "\n"
    "kernel void trace_tet_cage(\n"
    "    constant TraceParams &p [[buffer(0)]],\n"
    "    device float4 *out      [[buffer(1)]],\n"
    "    instance_acceleration_structure scene [[buffer(2)]],\n"
    "    uint2 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    if (gid.x >= p.width || gid.y >= p.height) return;\n"
    "    float u = ((float)gid.x + 0.5f) / (float)p.width * 2.0f - 1.0f;\n"
    "    float v = 1.0f - ((float)gid.y + 0.5f) / (float)p.height * 2.0f;\n"
    "    ray r;\n"
    "    r.origin = float3(0.0f, 0.25f, 3.2f);\n"
    "    r.direction = normalize(float3(u * 0.72f, v * 0.72f - 0.06f, -1.0f));\n"
    "    r.min_distance = 0.001f;\n"
    "    r.max_distance = 50.0f;\n"
    "    intersector<triangle_data, instancing> it;\n"
    "    auto res = it.intersect(r, scene, 0xFF);\n"
    "    uint idx = gid.y * p.width + gid.x;\n"
    "    if (res.type == intersection_type::triangle) {\n"
    "        out[idx] = float4(1.0f, res.distance, res.triangle_barycentric_coord.x, res.triangle_barycentric_coord.y);\n"
    "    } else {\n"
    "        out[idx] = float4(0.0f, -1.0f, 0.0f, 0.0f);\n"
    "    }\n"
    "}\n";

static NSString *const kTraceMlasShaderSource = @
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "using namespace metal::raytracing;\n"
    "struct TraceParams { uint width; uint height; uint reserved0; uint reserved1; };\n"
    "kernel void trace_tet_cage_d2(\n"
    "    constant TraceParams &p [[buffer(0)]],\n"
    "    device float4 *out      [[buffer(1)]],\n"
    "    instance_acceleration_structure scene [[buffer(2)]],\n"
    "    uint2 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    if (gid.x >= p.width || gid.y >= p.height) return;\n"
    "    float u = ((float)gid.x + 0.5f) / (float)p.width * 2.0f - 1.0f;\n"
    "    float v = 1.0f - ((float)gid.y + 0.5f) / (float)p.height * 2.0f;\n"
    "    ray r;\n"
    "    r.origin = float3(0.0f, 0.25f, 3.2f);\n"
    "    r.direction = normalize(float3(u * 0.72f, v * 0.72f - 0.06f, -1.0f));\n"
    "    r.min_distance = 0.001f;\n"
    "    r.max_distance = 50.0f;\n"
    "    intersector<triangle_data, instancing, max_levels<3>> it;\n"
    "    auto res = it.intersect(r, scene, 0xFF);\n"
    "    uint idx = gid.y * p.width + gid.x;\n"
    "    if (res.type == intersection_type::triangle) {\n"
    "        out[idx] = float4(1.0f, res.distance, res.triangle_barycentric_coord.x, res.triangle_barycentric_coord.y);\n"
    "    } else {\n"
    "        out[idx] = float4(0.0f, -1.0f, 0.0f, 0.0f);\n"
    "    }\n"
    "}\n";

static void makeRippledTorus(uint32_t segU, uint32_t segV,
                             garnet_tet_vertex_t **vertsOut, uint32_t *vcountOut,
                             uint32_t **idxOut, uint32_t *tcountOut) {
    const uint32_t vcount = segU * segV;
    const uint32_t tcount = segU * segV * 2u;
    garnet_tet_vertex_t *verts = (garnet_tet_vertex_t *)malloc(vcount * sizeof(*verts));
    uint32_t *idx = (uint32_t *)malloc((size_t)tcount * 3u * sizeof(*idx));
    require(verts != NULL && idx != NULL, "mesh alloc");

    for (uint32_t iu = 0u; iu < segU; ++iu) {
        double u = (2.0 * M_PI * (double)iu) / (double)segU;
        for (uint32_t iv = 0u; iv < segV; ++iv) {
            double v = (2.0 * M_PI * (double)iv) / (double)segV;
            double R = 0.95 + 0.08 * sin(3.0 * u);
            double r = 0.28 + 0.04 * cos(4.0 * u + 2.0 * v);
            double x = (R + r * cos(v)) * cos(u);
            double y = (R + r * cos(v)) * sin(u) * 0.85;
            double z = r * sin(v) + 0.10 * sin(2.0 * u);
            verts[iu * segV + iv] = (garnet_tet_vertex_t){ (float)x, (float)y, (float)z };
        }
    }
    uint32_t ti = 0u;
    for (uint32_t iu = 0u; iu < segU; ++iu) {
        uint32_t iu1 = (iu + 1u) % segU;
        for (uint32_t iv = 0u; iv < segV; ++iv) {
            uint32_t iv1 = (iv + 1u) % segV;
            uint32_t i00 = iu * segV + iv;
            uint32_t i10 = iu1 * segV + iv;
            uint32_t i11 = iu1 * segV + iv1;
            uint32_t i01 = iu * segV + iv1;
            idx[ti * 3u + 0u] = i00; idx[ti * 3u + 1u] = i10; idx[ti * 3u + 2u] = i11; ti++;
            idx[ti * 3u + 0u] = i00; idx[ti * 3u + 1u] = i11; idx[ti * 3u + 2u] = i01; ti++;
        }
    }
    *vertsOut = verts; *vcountOut = vcount;
    *idxOut = idx; *tcountOut = tcount;
}

static garnet_tet_vertex_t deformTwistBend(garnet_tet_vertex_t p, float phase) {
    float theta = 0.75f * sinf(phase) * p.x;
    float ct = cosf(theta), st = sinf(theta);
    float ry = ct * p.y - st * p.z;
    float rz = st * p.y + ct * p.z;
    return (garnet_tet_vertex_t){
        p.x * 1.05f + 0.12f * ry,
        ry + 0.14f * p.x * p.x * cosf(phase * 0.5f),
        rz * 0.96f,
    };
}

/* The deformed mesh in world space, traced on the CPU to judge rays on which the two structures differ. */
static const garnet_tet_vertex_t *gCpuVerts;
static const uint32_t *gCpuIndices;
static uint32_t gCpuTris;

/* Nearest crossing whose barycentrics are all at least `margin` (negative: also just outside). */
static double cpuNearest(uint32_t x, uint32_t y, uint32_t w, uint32_t h, double margin) {
    const double o[3] = { 0.0, 0.25, 3.2 };
    double d[3] = { ((x + 0.5) / w * 2.0 - 1.0) * 0.72, (1.0 - (y + 0.5) / h * 2.0) * 0.72 - 0.06, -1.0 };
    const double len = sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    for (int a = 0; a < 3; ++a) d[a] /= len;
    double best = INFINITY;
    for (uint32_t t = 0u; t < gCpuTris; ++t) {
        const garnet_tet_vertex_t *v[3];
        for (int k = 0; k < 3; ++k) v[k] = &gCpuVerts[gCpuIndices[t * 3u + k]];
        const double e1[3] = { v[1]->x - v[0]->x, v[1]->y - v[0]->y, v[1]->z - v[0]->z };
        const double e2[3] = { v[2]->x - v[0]->x, v[2]->y - v[0]->y, v[2]->z - v[0]->z };
        const double s[3] = { o[0] - v[0]->x, o[1] - v[0]->y, o[2] - v[0]->z };
        const double p[3] = { d[1] * e2[2] - d[2] * e2[1], d[2] * e2[0] - d[0] * e2[2], d[0] * e2[1] - d[1] * e2[0] };
        const double q[3] = { s[1] * e1[2] - s[2] * e1[1], s[2] * e1[0] - s[0] * e1[2], s[0] * e1[1] - s[1] * e1[0] };
        const double det = e1[0] * p[0] + e1[1] * p[1] + e1[2] * p[2];
        if (fabs(det) < 1e-14) continue;
        const double u = (s[0] * p[0] + s[1] * p[1] + s[2] * p[2]) / det;
        const double b = (d[0] * q[0] + d[1] * q[1] + d[2] * q[2]) / det;
        const double c = (e2[0] * q[0] + e2[1] * q[1] + e2[2] * q[2]) / det;
        if (fmin(fmin(u, b), 1.0 - u - b) >= margin && c > 1e-3 && c < best) best = c;
    }
    return best;
}

/* A ray through the exact edge of a silhouette may take the near or the far surface. That is only
 * accepted when the CPU finds both answers: the near one appears once the triangles are widened by
 * a hair, the far one once they are narrowed by a hair. */
static BOOL onSilhouetteEdge(uint32_t i, uint32_t w, uint32_t h, float a, float b) {
    const double near = cpuNearest(i % w, i / w, w, h, -1e-3), far = cpuNearest(i % w, i / w, w, h, 1e-3);
    return fabs(fmin(a, b) - near) < 2e-3 && fabs(fmax(a, b) - far) < 2e-3;
}

static void verifyPixelParity(const TracePixel *refPx, const TracePixel *gotPx,
                              uint32_t width, uint32_t height, const char *label) {
    const uint32_t pixelCount = width * height;
    uint32_t refHits = 0u, gotHits = 0u, bothHits = 0u, mismatch = 0u, edge = 0u, wrong = 0u;
    float maxDistErr = 0.0f;
    for (uint32_t i = 0u; i < pixelCount; ++i) {
        BOOL rh = refPx[i].hit > 0.5f;
        BOOL gh = gotPx[i].hit > 0.5f;
        if (rh) refHits++;
        if (gh) gotHits++;
        if (rh && gh) {
            bothHits++;
            float err = fabsf(refPx[i].distance - gotPx[i].distance);
            if (err >= 2e-3f) {
                BOOL ok = onSilhouetteEdge(i, width, height, refPx[i].distance, gotPx[i].distance);
                printf("%s ray %u,%u: reference t=%.5f got t=%.5f cpu t=%.5f (widened %.5f narrowed %.5f)%s\n",
                       label, i % width, i / width, (double)refPx[i].distance, (double)gotPx[i].distance,
                       cpuNearest(i % width, i / width, width, height, 0.0),
                       cpuNearest(i % width, i / width, width, height, -1e-3),
                       cpuNearest(i % width, i / width, width, height, 1e-3), ok ? " on an edge" : "");
                if (ok) edge++; else wrong++;
                continue;
            }
            if (err > maxDistErr) maxDistErr = err;
        } else if (rh != gh) {
            mismatch++;
        }
    }
    double mismatchPct = (double)mismatch * 100.0 / (double)pixelCount;
    printf("%s hits=%u/%u both=%u mismatch=%u (%.3f%%) max_dist_err=%.2e edge_rays=%u wrong=%u\n",
           label, gotHits, refHits, bothHits, mismatch, mismatchPct, (double)maxDistErr, edge, wrong);
    require(refHits > 1000u && bothHits > 1000u, "insufficient ray hit coverage");
    require(mismatchPct < 0.5, "excessive hit/miss silhouette divergence vs ground truth");
    require(wrong == 0u, "hit-distance error exceeded 2e-3 vs ground truth BLAS");
    require(edge * 1000u <= bothHits, "too many rays differ on silhouette edges");
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IONBF, 0);
        if (argc < 2) {
            fprintf(stderr, "Usage: %s BUNDLE|--reference [--shader PATH] [--iters N]\n", argv[0]);
            return 2;
        }
        const char *shaderPath = NULL;
        uint32_t benchIters = 5u;
        for (int i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "--shader") == 0 && i + 1 < argc) {
                shaderPath = argv[++i];
            } else if (strcmp(argv[i], "--iters") == 0 && i + 1 < argc) {
                long n = strtol(argv[++i], NULL, 10);
                if (n >= 1 && n <= 200) benchIters = (uint32_t)n;
            }
        }

        BOOL reference = strcmp(argv[1], "--reference") == 0;
        id<MTLDevice> dev = nil;
        if (reference) {
            dev = MTLCreateSystemDefaultDevice();
        } else {
            setenv("GARNET_ALLOW", "1", 1);
            setenv("RDNA4M_ALLOW", "1", 1);
            NSError *err = nil;
            if (![[NSBundle bundleWithPath:@(argv[1])] loadAndReturnError:&err]) {
                fprintf(stderr, "METAL3_RT_TET_CAGES_FAIL bundle load: %s\n",
                        err ? err.description.UTF8String : "unknown");
                return 1;
            }
            Class cls = objc_getClass("GarnetDevice");
            require(cls != Nil, "GarnetDevice class missing");
            dev = createGarnetDevice(cls);
        }
        require(dev != nil, "Metal device unavailable");
        require([dev supportsRaytracing], "device does not report supportsRaytracing");
        id<MTLCommandQueue> q = [dev newCommandQueue];
        require(q != nil, "command queue unavailable");

        /* 1. Compile garnet_tet_cages.metal standalone + ray-trace kernel via newLibraryWithSource:. */
        NSError *err = nil;
        NSString *tetMetalSrc = loadTetMetalSource(shaderPath);
        MTLCompileOptions *opts = [MTLCompileOptions new];
        if (@available(macOS 14.0, *)) {
            opts.languageVersion = MTLLanguageVersion3_1;
        } else {
            opts.languageVersion = MTLLanguageVersion3_0;
        }
        id<MTLLibrary> tetLib = [dev newLibraryWithSource:tetMetalSrc options:opts error:&err];
        if (!tetLib) {
            fprintf(stderr, "METAL3_RT_TET_CAGES_FAIL compile garnet_tet_cages.metal: %s\n",
                    err ? err.description.UTF8String : "unknown");
            return 1;
        }
        id<MTLFunction> updateFn = [tetLib newFunctionWithName:@"garnet_tet_update_instances"];
        require(updateFn != nil, "garnet_tet_update_instances kernel missing");
        id<MTLComputePipelineState> updatePso = [dev newComputePipelineStateWithFunction:updateFn error:&err];
        require(updatePso != nil, "update compute PSO failed");

        id<MTLLibrary> traceLib = [dev newLibraryWithSource:kTraceShaderSource options:opts error:&err];
        if (!traceLib) {
            fprintf(stderr, "METAL3_RT_TET_CAGES_FAIL compile trace shader: %s\n",
                    err ? err.description.UTF8String : "unknown");
            return 1;
        }
        id<MTLFunction> traceFn = [traceLib newFunctionWithName:@"trace_tet_cage"];
        require(traceFn != nil, "trace_tet_cage kernel missing");
        id<MTLComputePipelineState> tracePso = [dev newComputePipelineStateWithFunction:traceFn error:&err];
        require(tracePso != nil, "trace compute PSO failed");

        /* 2. Build watertight Freudenthal cage on a 1,536-triangle rippled torus. */
        garnet_tet_vertex_t *meshVerts = NULL;
        uint32_t *meshIdx = NULL;
        uint32_t meshVCount = 0u, meshTCount = 0u;
        makeRippledTorus(32u, 24u, &meshVerts, &meshVCount, &meshIdx, &meshTCount);

        garnet_tet_grid_opts_t gridOpts = { .nx = 4u, .ny = 4u, .nz = 3u, .padding_ratio = 0.02f };
        garnet_tet_cage_t cage;
        garnet_tet_err_t cerr = garnet_tet_build_grid_cage(
            meshVerts, meshVCount, meshIdx, meshTCount, &gridOpts, &cage);
        require(cerr == GARNET_TET_OK, "garnet_tet_build_grid_cage failed");
        printf("CAGE_BUILT grid=%ux%ux%u cells=%u/%u cage_verts=%u embedded_tris=%u\n",
               cage.grid_nx, cage.grid_ny, cage.grid_nz,
               cage.cell_count, cage.total_grid_cells,
               cage.cage_vert_count, cage.embedded_tri_count);

        /* 3. Build static per-cell Metal triangle micro-BLASes from packed buffers. */
        id<MTLBuffer> embRestVertBuf = [dev newBufferWithBytes:cage.embedded_rest_verts
                                                        length:cage.embedded_vert_count * sizeof(garnet_tet_vertex_t)
                                                       options:MTLResourceStorageModeShared];
        id<MTLBuffer> embIdxBuf = [dev newBufferWithBytes:cage.embedded_indices
                                                   length:(size_t)cage.embedded_tri_count * 3u * sizeof(uint32_t)
                                                  options:MTLResourceStorageModeShared];
        require(embRestVertBuf != nil && embIdxBuf != nil, "embedded mesh buffers alloc");

        NSMutableArray<id<MTLAccelerationStructure>> *microBlases =
            [NSMutableArray arrayWithCapacity:cage.cell_count];
        NSMutableArray<MTLPrimitiveAccelerationStructureDescriptor *> *microDescs =
            [NSMutableArray arrayWithCapacity:cage.cell_count];
        size_t *scratchOffsets = (size_t *)calloc(cage.cell_count, sizeof(size_t));
        require(scratchOffsets != NULL, "scratch offset table alloc");

        size_t totalBlasScratch = 0u;
        for (uint32_t ci = 0u; ci < cage.cell_count; ++ci) {
            const garnet_tet_cell_range_t r = cage.ranges[ci];
            MTLAccelerationStructureTriangleGeometryDescriptor *g =
                [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
            g.vertexBuffer = embRestVertBuf;
            g.vertexBufferOffset = (NSUInteger)r.first_vertex * sizeof(garnet_tet_vertex_t);
            g.vertexStride = sizeof(garnet_tet_vertex_t);
            g.indexBuffer = embIdxBuf;
            g.indexBufferOffset = (NSUInteger)r.first_triangle * 3u * sizeof(uint32_t);
            g.indexType = MTLIndexTypeUInt32;
            g.triangleCount = r.triangle_count;
            g.opaque = YES;

            MTLPrimitiveAccelerationStructureDescriptor *d =
                [MTLPrimitiveAccelerationStructureDescriptor descriptor];
            d.geometryDescriptors = @[ g ];
            d.usage = MTLAccelerationStructureUsageNone;

            MTLAccelerationStructureSizes sz = [dev accelerationStructureSizesWithDescriptor:d];
            require(sz.accelerationStructureSize > 0 && sz.buildScratchBufferSize > 0, "micro-BLAS sizes");
            id<MTLAccelerationStructure> as = [dev newAccelerationStructureWithSize:sz.accelerationStructureSize];
            require(as != nil, "micro-BLAS alloc");
            [microBlases addObject:as];
            [microDescs addObject:d];
            scratchOffsets[ci] = totalBlasScratch;
            totalBlasScratch = align_up(totalBlasScratch + sz.buildScratchBufferSize, 256u);
        }

        id<MTLBuffer> microScratch = [dev newBufferWithLength:totalBlasScratch
                                                      options:MTLResourceStorageModePrivate];
        require(microScratch != nil, "micro-BLAS scratch alloc");
        {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLAccelerationStructureCommandEncoder> enc = [cb accelerationStructureCommandEncoder];
            for (uint32_t ci = 0u; ci < cage.cell_count; ++ci) {
                [enc buildAccelerationStructure:microBlases[ci]
                                     descriptor:microDescs[ci]
                                  scratchBuffer:microScratch
                            scratchBufferOffset:scratchOffsets[ci]];
            }
            [enc endEncoding];
            finishOK(cb, "build_static_micro_blases");
        }
        free(scratchOffsets);

        /* 4. Deform cage vertices (twist + bend) and build ground-truth flat deformed BLAS + TLAS. */
        const float testPhase = 1.15f;
        garnet_tet_vertex_t *defCageVerts =
            (garnet_tet_vertex_t *)malloc(cage.cage_vert_count * sizeof(*defCageVerts));
        garnet_tet_vertex_t *gtDefVerts =
            (garnet_tet_vertex_t *)malloc(cage.embedded_vert_count * sizeof(*gtDefVerts));
        uint32_t *gtIndices =
            (uint32_t *)malloc((size_t)cage.embedded_tri_count * 3u * sizeof(*gtIndices));
        require(defCageVerts && gtDefVerts && gtIndices, "deformed buffer alloc");

        for (uint32_t vi = 0u; vi < cage.cage_vert_count; ++vi)
            defCageVerts[vi] = deformTwistBend(cage.cage_verts[vi], testPhase);

        for (uint32_t ci = 0u; ci < cage.cell_count; ++ci) {
            const garnet_tet_cell_t cell = cage.cells[ci];
            const garnet_tet_cell_range_t r = cage.ranges[ci];
            for (uint32_t lv = 0u; lv < r.vertex_count; ++lv) {
                garnet_tet_vertex_t uv = cage.embedded_unit_verts[r.first_vertex + lv];
                garnet_tet_bary_t bary = { uv.x, uv.y, uv.z };
                gtDefVerts[r.first_vertex + lv] = garnet_tet_eval_deformed_point(
                    defCageVerts[cell.v[0]], defCageVerts[cell.v[1]],
                    defCageVerts[cell.v[2]], defCageVerts[cell.v[3]], bary);
            }
            for (uint32_t lt = 0u; lt < r.triangle_count; ++lt) {
                uint32_t gtri = r.first_triangle + lt;
                for (uint32_t k = 0u; k < 3u; ++k) {
                    gtIndices[gtri * 3u + k] = r.first_vertex + cage.embedded_indices[gtri * 3u + k];
                }
            }
        }

        gCpuVerts = gtDefVerts; gCpuIndices = gtIndices; gCpuTris = cage.embedded_tri_count;
        id<MTLBuffer> gtVertBuf = [dev newBufferWithBytes:gtDefVerts
                                                   length:cage.embedded_vert_count * sizeof(garnet_tet_vertex_t)
                                                  options:MTLResourceStorageModeShared];
        id<MTLBuffer> gtIdxBuf = [dev newBufferWithBytes:gtIndices
                                                  length:(size_t)cage.embedded_tri_count * 3u * sizeof(uint32_t)
                                                 options:MTLResourceStorageModeShared];
        require(gtVertBuf != nil && gtIdxBuf != nil, "gt buffers alloc");

        MTLAccelerationStructureTriangleGeometryDescriptor *gtGeom =
            [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
        gtGeom.vertexBuffer = gtVertBuf;
        gtGeom.vertexStride = sizeof(garnet_tet_vertex_t);
        gtGeom.indexBuffer = gtIdxBuf;
        gtGeom.indexType = MTLIndexTypeUInt32;
        gtGeom.triangleCount = cage.embedded_tri_count;
        gtGeom.opaque = YES;

        MTLPrimitiveAccelerationStructureDescriptor *gtBlasDesc =
            [MTLPrimitiveAccelerationStructureDescriptor descriptor];
        gtBlasDesc.geometryDescriptors = @[ gtGeom ];
        gtBlasDesc.usage = MTLAccelerationStructureUsageRefit;

        MTLAccelerationStructureSizes gtBlasSizes = [dev accelerationStructureSizesWithDescriptor:gtBlasDesc];
        id<MTLAccelerationStructure> gtBlas = [dev newAccelerationStructureWithSize:gtBlasSizes.accelerationStructureSize];
        id<MTLBuffer> gtBlasScratch = [dev newBufferWithLength:gtBlasSizes.buildScratchBufferSize
                                                       options:MTLResourceStorageModePrivate];
        require(gtBlas != nil && gtBlasScratch != nil, "gt BLAS alloc");

        MTLAccelerationStructureInstanceDescriptor gtInst;
        memset(&gtInst, 0, sizeof(gtInst));
        gtInst.transformationMatrix.columns[0] = MTLPackedFloat3Make(1.0f, 0.0f, 0.0f);
        gtInst.transformationMatrix.columns[1] = MTLPackedFloat3Make(0.0f, 1.0f, 0.0f);
        gtInst.transformationMatrix.columns[2] = MTLPackedFloat3Make(0.0f, 0.0f, 1.0f);
        gtInst.transformationMatrix.columns[3] = MTLPackedFloat3Make(0.0f, 0.0f, 0.0f);
        gtInst.options = MTLAccelerationStructureInstanceOptionOpaque;
        gtInst.mask = 0xFFu;
        gtInst.accelerationStructureIndex = 0u;

        id<MTLBuffer> gtInstBuf = [dev newBufferWithBytes:&gtInst length:sizeof(gtInst)
                                                  options:MTLResourceStorageModeShared];
        MTLInstanceAccelerationStructureDescriptor *gtTlasDesc =
            [MTLInstanceAccelerationStructureDescriptor descriptor];
        gtTlasDesc.instancedAccelerationStructures = @[ gtBlas ];
        gtTlasDesc.instanceCount = 1u;
        gtTlasDesc.instanceDescriptorBuffer = gtInstBuf;
        gtTlasDesc.instanceDescriptorStride = sizeof(MTLAccelerationStructureInstanceDescriptor);
        gtTlasDesc.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeDefault;

        MTLAccelerationStructureSizes gtTlasSizes = [dev accelerationStructureSizesWithDescriptor:gtTlasDesc];
        id<MTLAccelerationStructure> gtTlas = [dev newAccelerationStructureWithSize:gtTlasSizes.accelerationStructureSize];
        id<MTLBuffer> gtTlasScratch = [dev newBufferWithLength:gtTlasSizes.buildScratchBufferSize
                                                       options:MTLResourceStorageModePrivate];
        require(gtTlas != nil && gtTlasScratch != nil, "gt TLAS alloc");

        const uint32_t imgW = 256u, imgH = 256u;
        const uint32_t pixelCount = imgW * imgH;
        TraceParams traceParams = { imgW, imgH, 0u, 0u };
        id<MTLBuffer> traceParamBuf = [dev newBufferWithBytes:&traceParams length:sizeof(traceParams)
                                                      options:MTLResourceStorageModeShared];
        id<MTLBuffer> gtOutBuf = [dev newBufferWithLength:pixelCount * sizeof(TracePixel)
                                                  options:MTLResourceStorageModeShared];
        id<MTLBuffer> cageOutBuf = [dev newBufferWithLength:pixelCount * sizeof(TracePixel)
                                                    options:MTLResourceStorageModeShared];
        require(traceParamBuf && gtOutBuf && cageOutBuf, "trace output buffers alloc");

        {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLAccelerationStructureCommandEncoder> enc = [cb accelerationStructureCommandEncoder];
            [enc buildAccelerationStructure:gtBlas descriptor:gtBlasDesc
                              scratchBuffer:gtBlasScratch scratchBufferOffset:0];
            [enc endEncoding];
            finishOK(cb, "build_gt_blas");
        }
        {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLAccelerationStructureCommandEncoder> enc = [cb accelerationStructureCommandEncoder];
            [enc buildAccelerationStructure:gtTlas descriptor:gtTlasDesc
                              scratchBuffer:gtTlasScratch scratchBufferOffset:0];
            [enc endEncoding];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:tracePso];
            [ce useResource:gtBlas usage:MTLResourceUsageRead];
            [ce setBuffer:traceParamBuf offset:0 atIndex:0];
            [ce setBuffer:gtOutBuf offset:0 atIndex:1];
            [ce setAccelerationStructure:gtTlas atBufferIndex:2];
            [ce dispatchThreads:MTLSizeMake(imgW, imgH, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [ce endEncoding];
            finishOK(cb, "build_and_trace_gt");
        }

        /* 5. GPU compute affine update -> Private instance buffer -> Flat TLAS -> ray trace. */
        id<MTLBuffer> defCageBuf = [dev newBufferWithBytes:defCageVerts
                                                    length:cage.cage_vert_count * sizeof(garnet_tet_vertex_t)
                                                   options:MTLResourceStorageModeShared];
        id<MTLBuffer> cellBuf = [dev newBufferWithBytes:cage.cells
                                                 length:cage.cell_count * sizeof(garnet_tet_cell_t)
                                                options:MTLResourceStorageModeShared];
        id<MTLBuffer> restInvBuf = [dev newBufferWithBytes:cage.rest_inv
                                                    length:cage.cell_count * sizeof(garnet_tet_mat3x4_t)
                                                   options:MTLResourceStorageModeShared];
        /* Private instance buffer keeps the entire update->TLAS pipeline GPU-resident (zero CPU readback). */
        id<MTLBuffer> gpuInstBuf =
            [dev newBufferWithLength:cage.cell_count * sizeof(garnet_tet_mtl_instance_t)
                             options:MTLResourceStorageModePrivate];
        uint32_t zeroU32 = 0u;
        id<MTLBuffer> degenBuf = [dev newBufferWithBytes:&zeroU32 length:sizeof(zeroU32)
                                                 options:MTLResourceStorageModeShared];

        TetUpdateParams upParams = {
            .cell_count = cage.cell_count,
            .vert_count = cage.cage_vert_count,
            .use_rest_inv = 1u,
            .instance_options = (uint32_t)MTLAccelerationStructureInstanceOptionOpaque,
            .instance_mask = 0xFFu,
            .ift_offset_base = 0u,
            .ift_offset_stride = 0u,
            .as_index_base = 0u,
            .plane_eps = GARNET_TET_DEFAULT_EPS,
            .min_det = GARNET_TET_MIN_DET_DEFAULT,
            .user_id_base = 0u,
            .reserved = 0u,
        };
        id<MTLBuffer> upParamBuf = [dev newBufferWithBytes:&upParams length:sizeof(upParams)
                                                   options:MTLResourceStorageModeShared];
        require(defCageBuf && cellBuf && restInvBuf && gpuInstBuf && degenBuf && upParamBuf,
                "GPU cage buffers alloc");

        MTLInstanceAccelerationStructureDescriptor *cageTlasDesc =
            [MTLInstanceAccelerationStructureDescriptor descriptor];
        cageTlasDesc.instancedAccelerationStructures = microBlases;
        cageTlasDesc.instanceCount = cage.cell_count;
        cageTlasDesc.instanceDescriptorBuffer = gpuInstBuf;
        cageTlasDesc.instanceDescriptorStride = sizeof(garnet_tet_mtl_instance_t);
        cageTlasDesc.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeDefault;

        MTLAccelerationStructureSizes cageTlasSizes =
            [dev accelerationStructureSizesWithDescriptor:cageTlasDesc];
        require(cageTlasSizes.accelerationStructureSize > 0 && cageTlasSizes.buildScratchBufferSize > 0,
                "cage TLAS sizes");
        id<MTLAccelerationStructure> cageFlatTlas =
            [dev newAccelerationStructureWithSize:cageTlasSizes.accelerationStructureSize];
        id<MTLBuffer> cageTlasScratch = [dev newBufferWithLength:cageTlasSizes.buildScratchBufferSize
                                                         options:MTLResourceStorageModePrivate];
        require(cageFlatTlas && cageTlasScratch, "cage Flat TLAS alloc");

        {
            *(uint32_t *)degenBuf.contents = 0u;
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> uce = [cb computeCommandEncoder];
            [uce setComputePipelineState:updatePso];
            [uce setBuffer:defCageBuf offset:0 atIndex:0];
            [uce setBuffer:cellBuf offset:0 atIndex:1];
            [uce setBuffer:restInvBuf offset:0 atIndex:2];
            [uce setBuffer:gpuInstBuf offset:0 atIndex:3];
            [uce setBuffer:upParamBuf offset:0 atIndex:4];
            [uce setBuffer:degenBuf offset:0 atIndex:5];
            NSUInteger tpg = MIN((NSUInteger)64u, updatePso.maxTotalThreadsPerThreadgroup);
            [uce dispatchThreads:MTLSizeMake(cage.cell_count, 1, 1)
           threadsPerThreadgroup:MTLSizeMake(tpg, 1, 1)];
            [uce endEncoding];

            id<MTLAccelerationStructureCommandEncoder> aenc = [cb accelerationStructureCommandEncoder];
            [aenc buildAccelerationStructure:cageFlatTlas descriptor:cageTlasDesc
                               scratchBuffer:cageTlasScratch scratchBufferOffset:0];
            [aenc endEncoding];

            id<MTLComputeCommandEncoder> tce = [cb computeCommandEncoder];
            [tce setComputePipelineState:tracePso];
            for (id<MTLAccelerationStructure> b in microBlases)
                [tce useResource:b usage:MTLResourceUsageRead];
            [tce setBuffer:traceParamBuf offset:0 atIndex:0];
            [tce setBuffer:cageOutBuf offset:0 atIndex:1];
            [tce setAccelerationStructure:cageFlatTlas atBufferIndex:2];
            [tce dispatchThreads:MTLSizeMake(imgW, imgH, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [tce endEncoding];
            finishOK(cb, "gpu_update_flat_tlas_trace");
        }

        uint32_t gpuDegenCount = *(const uint32_t *)degenBuf.contents;
        require(gpuDegenCount == 0u, "GPU instance update reported degenerate/inverted cells");
        verifyPixelParity((const TracePixel *)gtOutBuf.contents,
                          (const TracePixel *)cageOutBuf.contents,
                          imgW, imgH, "FLAT_TLAS_PARITY");

        /* 6. Timed benchmark loop: per-frame cage deformation + GPU compute update + Flat TLAS + trace. */
        double cageWallSum = 0.0, cageGpuSum = 0.0;
        uint32_t cageGpuSamples = 0u;
        garnet_tet_vertex_t *defCageMapped = (garnet_tet_vertex_t *)defCageBuf.contents;
        for (uint32_t it = 0u; it < benchIters; ++it) {
            float framePhase = testPhase + 0.08f * (float)(it + 1u);
            for (uint32_t vi = 0u; vi < cage.cage_vert_count; ++vi)
                defCageMapped[vi] = deformTwistBend(cage.cage_verts[vi], framePhase);

            double t0 = now_ms();
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> uce = [cb computeCommandEncoder];
            [uce setComputePipelineState:updatePso];
            [uce setBuffer:defCageBuf offset:0 atIndex:0];
            [uce setBuffer:cellBuf offset:0 atIndex:1];
            [uce setBuffer:restInvBuf offset:0 atIndex:2];
            [uce setBuffer:gpuInstBuf offset:0 atIndex:3];
            [uce setBuffer:upParamBuf offset:0 atIndex:4];
            [uce setBuffer:degenBuf offset:0 atIndex:5];
            NSUInteger tpg = MIN((NSUInteger)64u, updatePso.maxTotalThreadsPerThreadgroup);
            [uce dispatchThreads:MTLSizeMake(cage.cell_count, 1, 1)
           threadsPerThreadgroup:MTLSizeMake(tpg, 1, 1)];
            [uce endEncoding];

            id<MTLAccelerationStructureCommandEncoder> aenc = [cb accelerationStructureCommandEncoder];
            [aenc buildAccelerationStructure:cageFlatTlas descriptor:cageTlasDesc
                               scratchBuffer:cageTlasScratch scratchBufferOffset:0];
            [aenc endEncoding];

            id<MTLComputeCommandEncoder> tce = [cb computeCommandEncoder];
            [tce setComputePipelineState:tracePso];
            for (id<MTLAccelerationStructure> b in microBlases)
                [tce useResource:b usage:MTLResourceUsageRead];
            [tce setBuffer:traceParamBuf offset:0 atIndex:0];
            [tce setBuffer:cageOutBuf offset:0 atIndex:1];
            [tce setAccelerationStructure:cageFlatTlas atBufferIndex:2];
            [tce dispatchThreads:MTLSizeMake(imgW, imgH, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [tce endEncoding];
            finishOK(cb, "bench_cage_iter");
            cageWallSum += (now_ms() - t0);
            if (cb.GPUStartTime > 0.0 && cb.GPUEndTime >= cb.GPUStartTime) {
                cageGpuSum += (cb.GPUEndTime - cb.GPUStartTime) * 1e3;
                cageGpuSamples++;
            }
        }
        require(*(const uint32_t *)degenBuf.contents == 0u,
                "benchmark animation produced degenerate/inverted cage cell");
        printf("BENCH_FLAT_TLAS iters=%u mean_wall_ms=%.3f mean_gpu_ms=%.3f\n",
               benchIters, cageWallSum / (double)benchIters,
               cageGpuSamples ? (cageGpuSum / (double)cageGpuSamples) : 0.0);

        /* Restore testPhase TLAS before Depth-2 MDLAS parity probe against gtOutBuf. */
        for (uint32_t vi = 0u; vi < cage.cage_vert_count; ++vi)
            defCageMapped[vi] = deformTwistBend(cage.cage_verts[vi], testPhase);
        {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> uce = [cb computeCommandEncoder];
            [uce setComputePipelineState:updatePso];
            [uce setBuffer:defCageBuf offset:0 atIndex:0];
            [uce setBuffer:cellBuf offset:0 atIndex:1];
            [uce setBuffer:restInvBuf offset:0 atIndex:2];
            [uce setBuffer:gpuInstBuf offset:0 atIndex:3];
            [uce setBuffer:upParamBuf offset:0 atIndex:4];
            [uce setBuffer:degenBuf offset:0 atIndex:5];
            NSUInteger tpg = MIN((NSUInteger)64u, updatePso.maxTotalThreadsPerThreadgroup);
            [uce dispatchThreads:MTLSizeMake(cage.cell_count, 1, 1)
           threadsPerThreadgroup:MTLSizeMake(tpg, 1, 1)];
            [uce endEncoding];
            id<MTLAccelerationStructureCommandEncoder> aenc = [cb accelerationStructureCommandEncoder];
            [aenc buildAccelerationStructure:cageFlatTlas descriptor:cageTlasDesc
                               scratchBuffer:cageTlasScratch scratchBufferOffset:0];
            [aenc endEncoding];
            finishOK(cb, "restore_test_phase_tlas");
        }

        /* 7. Depth-2 nested MDLAS probe (requires MSL 3.2 max_levels<3>; ABI v4 is unconditional on Garnet). */
        id<MTLComputePipelineState> traceMlasPso = nil;
        if (@available(macOS 15.0, *)) {
            MTLCompileOptions *mopts = [MTLCompileOptions new];
            mopts.languageVersion = MTLLanguageVersion3_2;
            id<MTLLibrary> mlib = [dev newLibraryWithSource:kTraceMlasShaderSource options:mopts error:&err];
            id<MTLFunction> mfn = mlib ? [mlib newFunctionWithName:@"trace_tet_cage_d2"] : nil;
            if (mfn) traceMlasPso = [dev newComputePipelineStateWithFunction:mfn error:&err];
        }
        MTLInstanceAccelerationStructureDescriptor *rootDesc =
            [MTLInstanceAccelerationStructureDescriptor descriptor];
        rootDesc.instancedAccelerationStructures = @[ cageFlatTlas ];
        rootDesc.instanceCount = 1u;
        rootDesc.instanceDescriptorBuffer = gtInstBuf; /* identity transform, asIndex = 0 */
        rootDesc.instanceDescriptorStride = sizeof(MTLAccelerationStructureInstanceDescriptor);
        rootDesc.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeDefault;

        MTLAccelerationStructureSizes rootSizes = [dev accelerationStructureSizesWithDescriptor:rootDesc];
        if (!traceMlasPso) {
            printf("DEPTH2_MDLAS_SKIP multi-level ray query requires MSL 3.2\n");
        } else if (rootSizes.accelerationStructureSize > 0 && rootSizes.buildScratchBufferSize > 0) {
            id<MTLAccelerationStructure> rootMlas =
                [dev newAccelerationStructureWithSize:rootSizes.accelerationStructureSize];
            id<MTLBuffer> rootScratch =
                [dev newBufferWithLength:rootSizes.buildScratchBufferSize
                                 options:MTLResourceStorageModePrivate];
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLAccelerationStructureCommandEncoder> aenc = [cb accelerationStructureCommandEncoder];
            [aenc buildAccelerationStructure:rootMlas descriptor:rootDesc
                               scratchBuffer:rootScratch scratchBufferOffset:0];
            [aenc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status == MTLCommandBufferStatusCompleted && !cb.error) {
                id<MTLBuffer> mlasOutBuf = [dev newBufferWithLength:pixelCount * sizeof(TracePixel)
                                                            options:MTLResourceStorageModeShared];
                require(mlasOutBuf != nil, "mlas output buffer alloc");
                id<MTLCommandBuffer> tcb = [q commandBuffer];
                id<MTLComputeCommandEncoder> tce = [tcb computeCommandEncoder];
                [tce setComputePipelineState:traceMlasPso];
                [tce useResource:cageFlatTlas usage:MTLResourceUsageRead];
                for (id<MTLAccelerationStructure> b in microBlases)
                    [tce useResource:b usage:MTLResourceUsageRead];
                [tce setBuffer:traceParamBuf offset:0 atIndex:0];
                [tce setBuffer:mlasOutBuf offset:0 atIndex:1];
                [tce setAccelerationStructure:rootMlas atBufferIndex:2];
                [tce dispatchThreads:MTLSizeMake(imgW, imgH, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                [tce endEncoding];
                finishOK(tcb, "trace_depth2_mlas");
                verifyPixelParity((const TracePixel *)gtOutBuf.contents,
                                  (const TracePixel *)mlasOutBuf.contents,
                                  imgW, imgH, "DEPTH2_MDLAS_PARITY");
            } else {
                printf("DEPTH2_MDLAS_SKIP runtime declined nested instance AS (%s)\n",
                       cb.error ? cb.error.localizedDescription.UTF8String : "unsupported");
            }
        } else {
            printf("DEPTH2_MDLAS_SKIP device reported zero size for nested instance AS\n");
        }

        free(gtIndices);
        free(gtDefVerts);
        free(defCageVerts);
        garnet_tet_cage_free(&cage);
        free(meshIdx);
        free(meshVerts);

        printf("METAL3_RT_TET_CAGES_PASS\n");
        return 0;
    }
}
