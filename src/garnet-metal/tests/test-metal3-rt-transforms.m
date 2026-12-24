// Ray tracing against a CPU reference: every ray is also intersected with every world-space
// triangle on the CPU, so a wrong bound, a wrong transform or a lost closest hit shows up as a
// wrong hit/miss, distance, primitive, facing or barycentric.
//
// Covers rotated, scaled, sheared and mirrored instances of small and large triangle meshes, for
// every BLAS usage, and after refit, copy and compaction of both levels.
//
//   clang -arch x86_64 -fobjc-arc -O2 -framework Foundation -framework Metal test-metal3-rt-transforms.m
//   ./a.out /path/to/GarnetMetal.bundle   (or --reference for the system device)
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <objc/runtime.h>
#include <simd/simd.h>
#include <unistd.h>

@interface NSObject (GarnetTestAccelInit)
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
@end

static void require(BOOL ok, NSString *what) {
    if (ok) return;
    fprintf(stderr, "METAL3_RT_TRANSFORMS_FAIL %s\n", what.UTF8String);
    _exit(1);
}

static NSString *const kSource = @"\n\
#include <metal_stdlib>\n\
#include <metal_raytracing>\n\
using namespace metal; using namespace raytracing;\n\
struct Ray { packed_float3 o; float tmin; packed_float3 d; float tmax; };\n\
struct Hit { uint kind, inst, prim, front; float t, u, v; uint pad; };\n\
kernel void trace_isec(device const Ray *rays [[buffer(0)]], device Hit *out [[buffer(1)]],\n\
    instance_acceleration_structure as [[buffer(2)]], uint i [[thread_position_in_grid]]) {\n\
  Ray r = rays[i]; ray q(float3(r.o), float3(r.d), r.tmin, r.tmax);\n\
  intersector<triangle_data, instancing> s; s.assume_geometry_type(geometry_type::triangle);\n\
  auto h = s.intersect(q, as, 0xff); Hit o = {};\n\
  if (h.type == intersection_type::triangle) { o.kind = 1; o.inst = h.instance_id; o.prim = h.primitive_id;\n\
    o.front = h.triangle_front_facing; o.t = h.distance; o.u = h.triangle_barycentric_coord.x; o.v = h.triangle_barycentric_coord.y; }\n\
  out[i] = o; }\n\
kernel void trace_query(device const Ray *rays [[buffer(0)]], device Hit *out [[buffer(1)]],\n\
    instance_acceleration_structure as [[buffer(2)]], uint i [[thread_position_in_grid]]) {\n\
  Ray r = rays[i]; ray q(float3(r.o), float3(r.d), r.tmin, r.tmax);\n\
  intersection_params p; p.assume_geometry_type(geometry_type::triangle);\n\
  intersection_query<triangle_data, instancing> s(q, as, 0xff, p); while (s.next()) {} Hit o = {};\n\
  if (s.get_committed_intersection_type() == intersection_type::triangle) { o.kind = 1;\n\
    o.inst = s.get_committed_instance_id(); o.prim = s.get_committed_primitive_id();\n\
    o.front = s.is_committed_triangle_front_facing(); o.t = s.get_committed_distance();\n\
    float2 b = s.get_committed_triangle_barycentric_coord(); o.u = b.x; o.v = b.y; }\n\
  out[i] = o; }\n";

typedef struct { float o[3], tmin, d[3], tmax; } Ray;
typedef struct { uint32_t kind, inst, prim, front; float t, u, v; uint32_t pad; } Hit;
typedef struct { uint32_t tris, verts; float *v; uint32_t *i; } Mesh;

static uint32_t gSeed = 1;
static float rnd(void) { // [0,1)
    gSeed ^= gSeed << 13; gSeed ^= gSeed >> 17; gSeed ^= gSeed << 5;
    return (float)(gSeed >> 8) / 16777216.0f;
}
static float srnd(void) { return rnd() * 2.0f - 1.0f; }

static Mesh cubeMesh(void) {
    static const uint32_t idx[36] = {0,2,1, 1,2,3, 4,5,6, 5,7,6, 0,1,4, 1,5,4, 2,6,3, 3,6,7, 0,4,2, 2,4,6, 1,3,5, 3,7,5};
    Mesh m = {12, 8, malloc(96), malloc(144)};
    for (int k = 0; k < 8; ++k) for (int a = 0; a < 3; ++a) m.v[k * 3 + a] = ((k >> a) & 1) ? 1.0f : -1.0f;
    memcpy(m.i, idx, sizeof(idx));
    return m;
}
static Mesh soupMesh(uint32_t tris, float size) {
    Mesh m = {tris, tris * 3, malloc(tris * 36), malloc(tris * 12)};
    for (uint32_t t = 0; t < tris; ++t) {
        float c[3] = {srnd(), srnd(), srnd()};
        for (int k = 0; k < 3; ++k) for (int a = 0; a < 3; ++a) m.v[t * 9 + k * 3 + a] = c[a] + srnd() * size;
        for (int k = 0; k < 3; ++k) m.i[t * 3 + k] = t * 3 + k;
    }
    return m;
}
// Closed surface with shared vertices: neighbouring triangles compress together.
static Mesh torusMesh(uint32_t nu, uint32_t nv) {
    Mesh m = {nu * nv * 2, nu * nv, malloc(nu * nv * 12), malloc(nu * nv * 24)};
    for (uint32_t u = 0; u < nu; ++u) for (uint32_t v = 0; v < nv; ++v) {
        float a = 2 * M_PI * u / nu, b = 2 * M_PI * v / nv, r = 0.35f + 0.05f * sinf(5 * a + 3 * b), *p = m.v + (u * nv + v) * 3;
        p[0] = (0.75f + r * cosf(b)) * cosf(a); p[1] = r * sinf(b); p[2] = (0.75f + r * cosf(b)) * sinf(a);
        uint32_t q[4] = {u * nv + v, ((u + 1) % nu) * nv + v, u * nv + (v + 1) % nv, ((u + 1) % nu) * nv + (v + 1) % nv};
        uint32_t *i = m.i + (u * nv + v) * 6;
        i[0] = q[0]; i[1] = q[1]; i[2] = q[2]; i[3] = q[2]; i[4] = q[1]; i[5] = q[3];
    }
    return m;
}

static simd_float4x4 matAxis(simd_float3 axis, float ang) { return simd_matrix4x4(simd_quaternion(ang, simd_normalize(axis))); }
enum { kKinds = 6, kPerKind = 6, kInstances = kKinds * kPerKind };
static const char *const kKindName[kKinds] = {"identity", "rotated", "scaled", "sheared", "mirrored", "all"};
static simd_float4x4 instanceMatrix(uint32_t n) {
    simd_float4x4 m = matrix_identity_float4x4, s = m, h = m;
    uint32_t kind = n / kPerKind, step = n % kPerKind;
    simd_float3 axis = simd_make_float3(srnd(), srnd(), srnd() + 0.01f);
    if (kind == 1 || kind == 5) m = matAxis(axis, 0.1f + 0.25f * step);
    if (kind == 2 || kind == 5) { s.columns[0].x = 0.3f + rnd(); s.columns[1].y = 0.3f + rnd(); s.columns[2].z = 0.3f + rnd(); }
    if (kind == 3 || kind == 5) { h.columns[1].x = srnd(); h.columns[2].x = srnd(); h.columns[2].y = srnd(); }
    if (kind == 4 || kind == 5) s.columns[step % 3].x *= -1, s.columns[step % 3].y *= -1, s.columns[step % 3].z *= -1;
    m = simd_mul(m, simd_mul(h, s));
    m.columns[3] = simd_make_float4(kind * 3.2f - 8.0f, step * 3.2f - 8.0f, srnd(), 1);
    return m;
}

// `flip` undoes a mirroring matrix: facing follows the winding in the space of the mesh, which an
// instance transform does not change.
typedef struct { uint32_t inst, prim, flip; simd_double3 a, e1, e2; } WorldTri;
typedef struct { BOOL hit, unsure; uint32_t inst, prim, front; double t, u, v; } Ref;

// Closest hit over all triangles. `unsure` marks rays that pass within a hair of any edge at or
// before the hit, where the two implementations may rightly differ.
static Ref reference(const Ray *r, const WorldTri *tri, uint32_t n) {
    Ref best = {.t = r->tmax}; double unsureAt = INFINITY;
    simd_double3 o = {r->o[0], r->o[1], r->o[2]}, d = {r->d[0], r->d[1], r->d[2]};
    for (uint32_t i = 0; i < n; ++i) {
        simd_double3 p = simd_cross(d, tri[i].e2); double det = simd_dot(tri[i].e1, p);
        if (fabs(det) < 1e-12) continue;
        simd_double3 s = o - tri[i].a, q = simd_cross(s, tri[i].e1);
        double u = simd_dot(s, p) / det, v = simd_dot(d, q) / det, t = simd_dot(tri[i].e2, q) / det;
        double edge = fmin(fmin(u, v), 1 - u - v);
        if (edge < -2e-3 || t <= r->tmin) continue;
        if (edge < 2e-3) unsureAt = fmin(unsureAt, t);
        if (edge >= 0 && t < best.t) best = (Ref){YES, NO, tri[i].inst, tri[i].prim, (det > 0) != tri[i].flip, t, u, v};
    }
    best.unsure = unsureAt <= best.t + 1e-3;
    return best;
}

static id<MTLDevice> gDev; static id<MTLCommandQueue> gQueue; static id<MTLComputePipelineState> gPso[2];
static int gFailures;

static void finish(id<MTLCommandBuffer> cb, NSString *what) {
    [cb commit]; [cb waitUntilCompleted];
    if (cb.status == MTLCommandBufferStatusCompleted) return;
    ++gFailures; printf("BAD %s: %s\n", what.UTF8String, cb.error.description.UTF8String);
}
static id<MTLAccelerationStructure> build(MTLAccelerationStructureDescriptor *d, NSString *what) {
    MTLAccelerationStructureSizes z = [gDev accelerationStructureSizesWithDescriptor:d];
    id<MTLAccelerationStructure> as = [gDev newAccelerationStructureWithSize:z.accelerationStructureSize];
    id<MTLBuffer> scratch = [gDev newBufferWithLength:z.buildScratchBufferSize options:MTLResourceStorageModePrivate];
    require(as && scratch, [what stringByAppendingString:@": allocation"]);
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLAccelerationStructureCommandEncoder> e = [cb accelerationStructureCommandEncoder];
    [e buildAccelerationStructure:as descriptor:d scratchBuffer:scratch scratchBufferOffset:0];
    [e endEncoding]; finish(cb, what);
    return as;
}
static void refit(id<MTLAccelerationStructure> as, MTLAccelerationStructureDescriptor *d, NSString *what) {
    MTLAccelerationStructureSizes z = [gDev accelerationStructureSizesWithDescriptor:d];
    id<MTLBuffer> scratch = [gDev newBufferWithLength:MAX(z.refitScratchBufferSize, 16u) options:MTLResourceStorageModePrivate];
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLAccelerationStructureCommandEncoder> e = [cb accelerationStructureCommandEncoder];
    [e refitAccelerationStructure:as descriptor:d destination:nil scratchBuffer:scratch scratchBufferOffset:0];
    [e endEncoding]; finish(cb, what);
}
static id<MTLAccelerationStructure> duplicate(id<MTLAccelerationStructure> as, BOOL compact, NSString *what) {
    NSUInteger size = as.size;
    if (compact) {
        id<MTLBuffer> b = [gDev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [gQueue commandBuffer];
        id<MTLAccelerationStructureCommandEncoder> e = [cb accelerationStructureCommandEncoder];
        [e writeCompactedAccelerationStructureSize:as toBuffer:b offset:0]; [e endEncoding]; finish(cb, what);
        uint32_t s = *(uint32_t *)b.contents;
        require(s > 0 && s <= size, [NSString stringWithFormat:@"%@: compacted size %u of %lu", what, s, (unsigned long)size]);
        size = s;
    }
    id<MTLAccelerationStructure> out = [gDev newAccelerationStructureWithSize:size];
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLAccelerationStructureCommandEncoder> e = [cb accelerationStructureCommandEncoder];
    if (compact) [e copyAndCompactAccelerationStructure:as toAccelerationStructure:out];
    else [e copyAccelerationStructure:as toAccelerationStructure:out];
    [e endEncoding]; finish(cb, what);
    return out;
}

enum { kRays = 64 * 64 };
static void check(NSString *name, id<MTLAccelerationStructure> tlas, NSArray *blas, const Mesh *m, const simd_float4x4 *x, uint32_t inst) {
    uint32_t n = 0; WorldTri *w = malloc(sizeof(WorldTri) * m->tris * inst);
    for (uint32_t k = 0; k < inst; ++k) for (uint32_t t = 0; t < m->tris; ++t) {
        simd_double3 p[3];
        for (int c = 0; c < 3; ++c) { const float *v = m->v + m->i[t * 3 + c] * 3;
            for (int a = 0; a < 3; ++a) p[c][a] = (double)x[k].columns[0][a] * v[0] + (double)x[k].columns[1][a] * v[1] + (double)x[k].columns[2][a] * v[2] + x[k].columns[3][a]; }
        w[n++] = (WorldTri){k, t, simd_determinant(x[k]) < 0, p[0], p[1] - p[0], p[2] - p[0]};
    }
    id<MTLBuffer> rays = [gDev newBufferWithLength:kRays * sizeof(Ray) options:MTLResourceStorageModeShared];
    Ray *r = rays.contents;
    for (uint32_t i = 0; i < kRays; ++i) { // aimed near instance centres; direction length is not one
        simd_float4 c = x[i % inst].columns[3];
        float o[3] = {c.x + srnd() * 6, c.y + srnd() * 6, (i & 1) ? 12 : -12}, s = 0.2f + rnd();
        float g[3] = {c.x + srnd(), c.y + srnd(), c.z + srnd()};
        for (int a = 0; a < 3; ++a) r[i].o[a] = o[a], r[i].d[a] = (g[a] - o[a]) * s;
        r[i].tmin = 0.001f; r[i].tmax = (i % 7) ? 1000 : 1.0f / s;
    }
    Ref *ref = malloc(sizeof(Ref) * kRays); uint32_t hits = 0;
    for (uint32_t i = 0; i < kRays; ++i) { ref[i] = reference(&r[i], w, n); hits += ref[i].hit; }
    for (int p = 0; p < 2; ++p) {
        if (!gPso[p]) continue; // already counted as a failure
        id<MTLBuffer> out = [gDev newBufferWithLength:kRays * sizeof(Hit) options:MTLResourceStorageModeShared];
        memset(out.contents, 0xff, out.length);
        id<MTLCommandBuffer> cb = [gQueue commandBuffer]; id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:gPso[p]]; [e setBuffer:rays offset:0 atIndex:0]; [e setBuffer:out offset:0 atIndex:1];
        [e setAccelerationStructure:tlas atBufferIndex:2];
        for (id b in blas) [e useResource:b usage:MTLResourceUsageRead];
        [e dispatchThreads:MTLSizeMake(kRays, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)]; [e endEncoding];
        finish(cb, name);
        const Hit *h = out.contents; uint32_t lost = 0, extra = 0, far = 0, nearer = 0, id_ = 0, bary = 0, face = 0, sure = 0, shown = 0;
        uint32_t byKind[kKinds] = {0};
        for (uint32_t i = 0; i < kRays; ++i) {
            if (ref[i].unsure) continue;
            ++sure; BOOL bad = YES; double tol = 1e-4 * fmax(1, ref[i].t) + 2e-4;
            if (ref[i].hit && h[i].kind != 1) ++lost;
            else if (!ref[i].hit && h[i].kind != 0) ++extra;
            else if (!ref[i].hit) bad = NO;
            else if (h[i].t > ref[i].t + tol) ++far;
            else if (!(h[i].t >= ref[i].t - tol)) ++nearer;
            else if (h[i].inst != ref[i].inst || h[i].prim != ref[i].prim) ++id_;
            else if (!(fabs(h[i].u - ref[i].u) < 3e-3 && fabs(h[i].v - ref[i].v) < 3e-3)) ++bary;
            else if (h[i].front != ref[i].front) ++face;
            else bad = NO;
            if (!bad) continue;
            byKind[(ref[i].hit ? ref[i].inst : h[i].inst % inst) / kPerKind % kKinds]++;
            if (shown++ < 3) printf("  ray %u: want hit=%d inst=%u prim=%u front=%u t=%.5f uv=%.4f,%.4f; got hit=%u inst=%u prim=%u front=%u t=%.5f uv=%.4f,%.4f\n",
                i, ref[i].hit, ref[i].inst, ref[i].prim, ref[i].front, ref[i].t, ref[i].u, ref[i].v, h[i].kind, h[i].inst, h[i].prim, h[i].front, h[i].t, h[i].u, h[i].v);
        }
        uint32_t bad = lost + extra + far + nearer + id_ + bary + face;
        printf("%s %s/%s rays=%u hits=%u lost=%u extra=%u far=%u near=%u id=%u bary=%u face=%u", bad ? "BAD" : "ok ",
               name.UTF8String, p ? "query" : "intersector", sure, hits, lost, extra, far, nearer, id_, bary, face);
        if (bad) for (int k = 0; k < kKinds; ++k) printf(" %s=%u", kKindName[k], byKind[k]);
        printf("\n"); gFailures += bad != 0;
        require(sure > kRays / 2 && hits > kRays / 8, [name stringByAppendingString:@": the rays do not cover the scene"]);
    }
    free(ref); free(w);
}

static void writeInstances(id<MTLBuffer> b, const simd_float4x4 *x, uint32_t n) {
    MTLAccelerationStructureInstanceDescriptor *d = b.contents;
    for (uint32_t k = 0; k < n; ++k) {
        memset(&d[k], 0, sizeof(d[k])); d[k].mask = 0xff; d[k].options = MTLAccelerationStructureInstanceOptionOpaque;
        for (int c = 0; c < 4; ++c) d[k].transformationMatrix.columns[c] = MTLPackedFloat3Make(x[k].columns[c].x, x[k].columns[c].y, x[k].columns[c].z);
    }
}

static void runMesh(const char *meshName, Mesh m) {
    id<MTLBuffer> vb = [gDev newBufferWithBytes:m.v length:m.verts * 12 options:MTLResourceStorageModeShared];
    id<MTLBuffer> ib = [gDev newBufferWithBytes:m.i length:m.tris * 12 options:MTLResourceStorageModeShared];
    simd_float4x4 x[kInstances], still = matrix_identity_float4x4;
    for (uint32_t k = 0; k < kInstances; ++k) x[k] = instanceMatrix(k);
    static const struct { const char *name; NSUInteger usage; } usages[] = {
        {"static", MTLAccelerationStructureUsageNone}, {"refittable", MTLAccelerationStructureUsageRefit},
        {"fastbuild", MTLAccelerationStructureUsagePreferFastBuild}};
    for (int u = 0; u < 3; ++u) @autoreleasepool {
        MTLAccelerationStructureTriangleGeometryDescriptor *g = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
        g.vertexBuffer = vb; g.vertexStride = 12; g.indexBuffer = ib; g.indexType = MTLIndexTypeUInt32; g.triangleCount = m.tris; g.opaque = YES;
        MTLPrimitiveAccelerationStructureDescriptor *pd = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
        pd.geometryDescriptors = @[ g ]; pd.usage = usages[u].usage;
        NSString *tag = [NSString stringWithFormat:@"%s-%s", meshName, usages[u].name];
        id<MTLAccelerationStructure> blas = build(pd, tag);
        id<MTLBuffer> inst = [gDev newBufferWithLength:kInstances * sizeof(MTLAccelerationStructureInstanceDescriptor) options:MTLResourceStorageModeShared];
        MTLInstanceAccelerationStructureDescriptor *td = [MTLInstanceAccelerationStructureDescriptor descriptor];
        td.instanceDescriptorBuffer = inst; td.usage = MTLAccelerationStructureUsageRefit;
        void (^scene)(NSString *, id<MTLAccelerationStructure>, const simd_float4x4 *, uint32_t) =
            ^(NSString *what, id<MTLAccelerationStructure> b, const simd_float4x4 *mx, uint32_t n) {
                writeInstances(inst, mx, n); td.instancedAccelerationStructures = @[ b ]; td.instanceCount = n;
                NSString *full = [NSString stringWithFormat:@"%@-%@", tag, what];
                check(full, build(td, full), @[ b ], &m, mx, n);
            };
        scene(@"one", blas, &still, 1);
        scene(@"many", blas, x, kInstances);
        id<MTLAccelerationStructure> copy = duplicate(blas, NO, tag);
        scene(@"copied-blas", copy, x, kInstances);
        id<MTLAccelerationStructure> small = duplicate(blas, YES, tag);
        scene(@"compacted-blas", small, x, kInstances);

        // Move every instance, then refit, copy and compact the top level.
        id<MTLAccelerationStructure> tlas = build(td, tag);
        simd_float4x4 y[kInstances];
        for (uint32_t k = 0; k < kInstances; ++k) { y[k] = simd_mul(x[k], matAxis(simd_make_float3(1, 2, 3), 0.7f)); y[k].columns[3].z += srnd(); }
        writeInstances(inst, y, kInstances); refit(tlas, td, tag);
        check([tag stringByAppendingString:@"-refit-tlas"], tlas, @[ small ], &m, y, kInstances);
        check([tag stringByAppendingString:@"-copied-tlas"], duplicate(tlas, NO, tag), @[ small ], &m, y, kInstances);
        check([tag stringByAppendingString:@"-compacted-tlas"], duplicate(tlas, YES, tag), @[ small ], &m, y, kInstances);

        if (usages[u].usage == MTLAccelerationStructureUsageRefit) {
            Mesh moved = m; moved.v = malloc(m.verts * 12);
            for (uint32_t k = 0; k < m.verts; ++k) { moved.v[k * 3] = m.v[k * 3] + 0.3f * m.v[k * 3 + 1]; moved.v[k * 3 + 1] = m.v[k * 3 + 1] * 0.8f; moved.v[k * 3 + 2] = m.v[k * 3 + 2] * 1.2f; }
            memcpy(vb.contents, moved.v, m.verts * 12); refit(blas, pd, tag); refit(copy, pd, tag);
            for (int c = 0; c < 2; ++c) {
                writeInstances(inst, x, kInstances); td.instancedAccelerationStructures = @[ c ? copy : blas ];
                NSString *full = [tag stringByAppendingString:c ? @"-refit-copied-blas" : @"-refit-blas"];
                check(full, build(td, full), @[ c ? copy : blas ], &moved, x, kInstances);
            }
            memcpy(vb.contents, m.v, m.verts * 12); free(moved.v);
        }
    }
    free(m.v); free(m.i);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IONBF, 0);
        require(argc == 2, @"usage: BUNDLE|--reference");
        if (strcmp(argv[1], "--reference") == 0) gDev = MTLCreateSystemDefaultDevice();
        else {
            setenv("RDNA4M_ALLOW", "1", 1); NSError *err = nil;
            require([[NSBundle bundleWithPath:@(argv[1])] loadAndReturnError:&err], [NSString stringWithFormat:@"bundle load: %@", err]);
            Class cls = objc_getClass("GarnetDevice"); require(cls != Nil, @"GarnetDevice missing");
            gDev = [[cls alloc] init];
            if ([gDev respondsToSelector:sel_registerName("initLimits")]) ((void (*)(id, SEL))[(NSObject *)gDev methodForSelector:sel_registerName("initLimits")])(gDev, sel_registerName("initLimits"));
        }
        require(gDev != nil && gDev.supportsRaytracing, @"device without ray tracing");
        gQueue = [gDev newCommandQueue]; NSError *err = nil;
        MTLCompileOptions *o = [MTLCompileOptions new]; o.languageVersion = MTLLanguageVersion3_0;
        id<MTLLibrary> lib = [gDev newLibraryWithSource:kSource options:o error:&err];
        require(lib != nil, [NSString stringWithFormat:@"library: %@", err]);
        NSArray *names = @[ @"trace_isec", @"trace_query" ];
        for (int p = 0; p < 2; ++p) {
            gPso[p] = [gDev newComputePipelineStateWithFunction:[lib newFunctionWithName:names[p]] error:&err];
            if (!gPso[p]) { ++gFailures; fprintf(stderr, "pipeline %s: %s\n", [names[p] UTF8String], err.description.UTF8String); }
        }
        runMesh("cube", cubeMesh());
        runMesh("soup", soupMesh(96, 0.35f));
        runMesh("torus", torusMesh(20, 12));
        require(gFailures == 0, [NSString stringWithFormat:@"%d scenes differ from the CPU reference", gFailures]);
        printf("METAL3_RT_TRANSFORMS_OK\n");
    }
    return 0;
}
