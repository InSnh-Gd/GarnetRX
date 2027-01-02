#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>
#import <objc/runtime.h>
#import <simd/simd.h>

#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../garnet-fx/garnet_fx_pacing.h"

@interface NSObject (GarnetPTFXInit)
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
@end

typedef enum {
    PTModeNative = 0,
    PTModeApple = 1,
    PTModeFSR3Upscale = 2,
    PTModeFSR3FrameGen = 3,
} PTMode;

typedef struct {
    simd_float4 normal;
    simd_float4 albedo;
    simd_float4 emission;
    float roughness;
    float reactive;
    float pad0;
    float pad1;
} PTTriMeta;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t frame;
    uint32_t spp;
    uint32_t bounces;
    uint32_t pad0;
    float jitterX;
    float jitterY;
    float tanHalfFov;
    float aspect;
    float nearPlane;
    float pad1;
    simd_float4 camPos;
    simd_float4 camRight;
    simd_float4 camUp;
    simd_float4 camFwd;
    simd_float4 prevCamPos;
    simd_float4 prevCamRight;
    simd_float4 prevCamUp;
    simd_float4 prevCamFwd;
    simd_float4x4 curCube;
    simd_float4x4 invCurCube;
    simd_float4x4 prevCube;
} PTParams;

static void failf(const char *msg) __attribute__((noreturn));
static void failf(const char *msg) {
    fprintf(stderr, "PATHTRACER_FX_FAIL: %s\n", msg);
    exit(1);
}

static void require(BOOL cond, const char *msg) {
    if (!cond) failf(msg);
}

static id<MTLDevice> create_garnet_device(Class cls) {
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

static float halton(uint32_t index, uint32_t base) {
    float f = 1.0f, r = 0.0f;
    uint32_t i = index;
    while (i > 0) {
        f /= (float)base;
        r += f * (float)(i % base);
        i /= base;
    }
    return r - 0.5f;
}

static float half_to_float(uint16_t h) {
    uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
    uint32_t exp = (uint32_t)(h >> 10) & 0x1fu;
    uint32_t mant = (uint32_t)(h & 0x03ffu);
    uint32_t bits = 0;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            exp = 127 - 14;
            while ((mant & 0x0400u) == 0) {
                mant <<= 1;
                --exp;
            }
            mant &= 0x03ffu;
            bits = sign | (exp << 23) | (mant << 13);
        }
    } else if (exp == 31) {
        bits = sign | 0x7f800000u | (mant << 13);
    } else {
        bits = sign | ((exp + (127 - 15)) << 23) | (mant << 13);
    }
    float out = 0.0f;
    memcpy(&out, &bits, sizeof(out));
    return out;
}

static void finish_cb(id<MTLCommandBuffer> cb, const char *tag) {
    require(cb != nil, tag);
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted || cb.error) {
        fprintf(stderr, "PATHTRACER_FX_FAIL: %s status=%lu err=%s\n",
                tag, (unsigned long)cb.status, cb.error ? cb.error.localizedDescription.UTF8String : "(none)");
        exit(1);
    }
}

static id<MTLTexture> make_tex(id<MTLDevice> device, MTLPixelFormat fmt, NSUInteger w, NSUInteger h, MTLTextureUsage usage) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    d.storageMode = MTLStorageModePrivate;
    d.usage = usage;
    id<MTLTexture> t = [device newTextureWithDescriptor:d];
    require(t != nil, "newTextureWithDescriptor failed");
    return t;
}

static float *readback_rgba16f(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLTexture> tex) {
    const NSUInteger w = tex.width, h = tex.height;
    const size_t rowBytes = ((w * 8u) + 255u) & ~255u;
    id<MTLBuffer> staging = [device newBufferWithLength:rowBytes * h options:MTLResourceStorageModeShared];
    require(staging != nil, "staging buffer failed");
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(w, h, 1) toBuffer:staging destinationOffset:0
   destinationBytesPerRow:rowBytes destinationBytesPerImage:rowBytes * h];
    [blit endEncoding];
    finish_cb(cb, "readback_rgba16f");

    float *rgb = calloc((size_t)w * (size_t)h * 3u, sizeof(float));
    require(rgb != NULL, "calloc rgb failed");
    const uint8_t *base = (const uint8_t *)staging.contents;
    for (NSUInteger y = 0; y < h; ++y) {
        const uint8_t *row = base + y * rowBytes;
        for (NSUInteger x = 0; x < w; ++x) {
            const uint16_t *p = (const uint16_t *)(row + x * 8u);
            float r = half_to_float(p[0]);
            float g = half_to_float(p[1]);
            float b = half_to_float(p[2]);
            require(isfinite(r) && isfinite(g) && isfinite(b), "non-finite pixel in path tracer output");
            size_t idx = ((size_t)y * (size_t)w + (size_t)x) * 3u;
            rgb[idx + 0] = r;
            rgb[idx + 1] = g;
            rgb[idx + 2] = b;
        }
    }
    return rgb;
}

static float tonemap_srgb(float v) {
    if (v < 0.0f) v = 0.0f;
    float mapped = v / (1.0f + v);
    return powf(mapped, 1.0f / 2.2f);
}

static double tonemapped_psnr(const float *a, const float *b, NSUInteger w, NSUInteger h) {
    const NSUInteger pad = 8;
    double sum = 0.0;
    size_t count = 0;
    for (NSUInteger y = pad; y + pad < h; ++y) {
        for (NSUInteger x = pad; x + pad < w; ++x) {
            size_t idx = ((size_t)y * (size_t)w + (size_t)x) * 3u;
            for (int c = 0; c < 3; ++c) {
                double d = (double)tonemap_srgb(a[idx + (size_t)c]) - (double)tonemap_srgb(b[idx + (size_t)c]);
                sum += d * d;
                ++count;
            }
        }
    }
    double mse = count ? (sum / (double)count) : 0.0;
    if (mse < 1e-12) return 99.0;
    return 10.0 * log10(1.0 / mse);
}

/* PSNR of a against b over the pixels where the two reference images differ, i.e. where the scene moved. */
static double moving_psnr(const float *a, const float *b, const float *ref0, const float *ref1,
                          NSUInteger w, NSUInteger h, size_t *outPixels) {
    double sum = 0.0;
    size_t count = 0;
    for (size_t i = 0; i < (size_t)w * h; ++i) {
        float moved = 0.0f;
        for (int c = 0; c < 3; ++c)
            moved = fmaxf(moved, fabsf(tonemap_srgb(ref0[i * 3 + c]) - tonemap_srgb(ref1[i * 3 + c])));
        if (moved < 0.1f) continue;
        ++count;
        for (int c = 0; c < 3; ++c) {
            const double d = (double)tonemap_srgb(a[i * 3 + c]) - (double)tonemap_srgb(b[i * 3 + c]);
            sum += d * d;
        }
    }
    *outPixels = count;
    const double mse = count ? sum / (3.0 * (double)count) : 0.0;
    return mse < 1e-12 ? 99.0 : 10.0 * log10(1.0 / mse);
}

static void write_ppm(const char *path, const float *rgb, NSUInteger w, NSUInteger h) {
    FILE *fp = fopen(path, "wb");
    require(fp != NULL, "fopen ppm failed");
    fprintf(fp, "P6\n%lu %lu\n255\n", (unsigned long)w, (unsigned long)h);
    uint8_t *line = malloc((size_t)w * 3u);
    require(line != NULL, "malloc ppm line failed");
    for (NSUInteger y = 0; y < h; ++y) {
        for (NSUInteger x = 0; x < w; ++x) {
            size_t idx = ((size_t)y * (size_t)w + (size_t)x) * 3u;
            for (int c = 0; c < 3; ++c) {
                float s = tonemap_srgb(rgb[idx + (size_t)c]);
                int q = (int)(s * 255.0f + 0.5f);
                if (q < 0) q = 0;
                if (q > 255) q = 255;
                line[x * 3u + (size_t)c] = (uint8_t)q;
            }
        }
        fwrite(line, 1, (size_t)w * 3u, fp);
    }
    free(line);
    fclose(fp);
}

static void append_quad(float *verts, uint32_t *vCount, PTTriMeta *metas, uint32_t *tCount,
                        simd_float3 a, simd_float3 b, simd_float3 c, simd_float3 d,
                        simd_float3 n, simd_float3 albedo, simd_float3 emission,
                        float roughness, float reactive) {
    const simd_float3 tri[6] = {a, b, c, a, c, d};
    for (int i = 0; i < 6; ++i) {
        uint32_t o = (*vCount) * 3u;
        verts[o + 0] = tri[i].x;
        verts[o + 1] = tri[i].y;
        verts[o + 2] = tri[i].z;
        ++(*vCount);
    }
    for (int k = 0; k < 2; ++k) {
        PTTriMeta m = {
            .normal = simd_make_float4(n.x, n.y, n.z, 0.0f),
            .albedo = simd_make_float4(albedo.x, albedo.y, albedo.z, 1.0f),
            .emission = simd_make_float4(emission.x, emission.y, emission.z, 0.0f),
            .roughness = roughness,
            .reactive = reactive,
        };
        metas[(*tCount)++] = m;
    }
}

static simd_float4x4 cube_matrix(float frame) {
    const float angle = 0.08f * frame;
    const float c = cosf(angle), s = sinf(angle);
    const float ox = 0.32f * cosf(angle * 0.7f);
    const float oy = -0.35f + 0.14f * sinf(angle * 1.1f);
    const float oz = -0.10f + 0.22f * sinf(angle * 0.7f);
    simd_float4x4 m = matrix_identity_float4x4;
    m.columns[0] = simd_make_float4(c, 0.0f, s, 0.0f);
    m.columns[1] = simd_make_float4(0.0f, 1.0f, 0.0f, 0.0f);
    m.columns[2] = simd_make_float4(-s, 0.0f, c, 0.0f);
    m.columns[3] = simd_make_float4(ox, oy, oz, 1.0f);
    return m;
}

static MTLPackedFloat4x3 pack_4x3(simd_float4x4 m) {
    MTLPackedFloat4x3 out;
    for (int i = 0; i < 4; ++i)
        out.columns[i] = MTLPackedFloat3Make(m.columns[i].x, m.columns[i].y, m.columns[i].z);
    return out;
}

static NSString *pathtracer_msl_source(void) {
    return @""
    "#include <metal_stdlib>\n"
    "#include <metal_raytracing>\n"
    "using namespace metal;\n"
    "using namespace metal::raytracing;\n"
    "struct PTTriMeta {\n"
    "    float4 normal;\n"
    "    float4 albedo;\n"
    "    float4 emission;\n"
    "    float roughness;\n"
    "    float reactive;\n"
    "    float pad0, pad1;\n"
    "};\n"
    "struct PTParams {\n"
    "    uint width, height, frame, spp;\n"
    "    uint bounces, pad0;\n"
    "    float jitterX, jitterY, tanHalfFov, aspect, nearPlane, pad1;\n"
    "    float4 camPos, camRight, camUp, camFwd;\n"
    "    float4 prevCamPos, prevCamRight, prevCamUp, prevCamFwd;\n"
    "    float4x4 curCube;\n"
    "    float4x4 invCurCube;\n"
    "    float4x4 prevCube;\n"
    "};\n"
    "static uint pcg_hash(thread uint &state) {\n"
    "    state = state * 747796405u + 2891336453u;\n"
    "    uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;\n"
    "    return (word >> 22u) ^ word;\n"
    "}\n"
    "static float rand01(thread uint &state) {\n"
    "    return float(pcg_hash(state)) * (1.0f / 4294967296.0f);\n"
    "}\n"
    "static float3 cosine_hemisphere(float3 n, thread uint &rng) {\n"
    "    float u1 = rand01(rng), u2 = rand01(rng);\n"
    "    float r = sqrt(u1);\n"
    "    float phi = 6.2831853f * u2;\n"
    "    float3 up = abs(n.y) < 0.95f ? float3(0.0f, 1.0f, 0.0f) : float3(1.0f, 0.0f, 0.0f);\n"
    "    float3 t = normalize(cross(up, n));\n"
    "    float3 b = cross(n, t);\n"
    "    return normalize(t * (r * cos(phi)) + b * (r * sin(phi)) + n * sqrt(max(0.0f, 1.0f - u1)));\n"
    "}\n"
    "static float2 project_pixel(float3 wp, float3 pos, float3 right, float3 up, float3 fwd, float tanHalf, float aspect, float2 size) {\n"
    "    float3 rel = wp - pos;\n"
    "    float z = max(dot(rel, fwd), 1e-4f);\n"
    "    float ndcX = dot(rel, right) / (z * tanHalf * aspect);\n"
    "    float ndcY = dot(rel, up) / (z * tanHalf);\n"
    "    return float2((ndcX * 0.5f + 0.5f) * size.x, (0.5f - ndcY * 0.5f) * size.y);\n"
    "}\n"
    "kernel void trace_frame(instance_acceleration_structure tlas [[buffer(0)]],\n"
    "                        constant PTParams &p [[buffer(1)]],\n"
    "                        constant PTTriMeta *metas [[buffer(2)]],\n"
    "                        texture2d<float, access::write> outColor [[texture(0)]],\n"
    "                        texture2d<float, access::write> outDepth [[texture(1)]],\n"
    "                        texture2d<float, access::write> outMotion [[texture(2)]],\n"
    "                        texture2d<float, access::write> outReactive [[texture(3)]],\n"
    "                        uint2 gid [[thread_position_in_grid]]) {\n"
    "    if (gid.x >= p.width || gid.y >= p.height) return;\n"
    "    float2 size = float2(float(p.width), float(p.height));\n"
    "    float2 px = float2(gid) + 0.5f + float2(p.jitterX, p.jitterY);\n"
    "    float2 ndc = float2((px.x / size.x) * 2.0f - 1.0f, 1.0f - (px.y / size.y) * 2.0f);\n"
    "    float3 primaryRo = p.camPos.xyz;\n"
    "    float3 primaryRd = normalize(p.camFwd.xyz + p.camRight.xyz * (ndc.x * p.tanHalfFov * p.aspect) + p.camUp.xyz * (ndc.y * p.tanHalfFov));\n"
    "\n"
    "    intersector<triangle_data, instancing> inter;\n"
    "    inter.assume_geometry_type(geometry_type::triangle);\n"
    "    inter.force_opacity(forced_opacity::opaque);\n"
    "\n"
    "    ray r;\n"
    "    r.origin = primaryRo;\n"
    "    r.direction = primaryRd;\n"
    "    r.min_distance = 0.001f;\n"
    "    r.max_distance = 100.0f;\n"
    "    auto firstHit = inter.intersect(r, tlas, 0xFF);\n"
    "    float revDepth = 0.0f;\n"
    "    float2 mv = float2(0.0f);\n"
    "    float reactive = 0.0f;\n"
    "    if (firstHit.type == intersection_type::triangle) {\n"
    "        float3 wp = primaryRo + primaryRd * firstHit.distance;\n"
    "        float zEye = max(dot(wp - p.camPos.xyz, p.camFwd.xyz), p.nearPlane);\n"
    "        revDepth = clamp(p.nearPlane / zEye, 0.0f, 1.0f);\n"
    "        float3 prevWp = wp;\n"
    "        if (firstHit.instance_id == 1u) {\n"
    "            float4 lp = p.invCurCube * float4(wp, 1.0f);\n"
    "            prevWp = (p.prevCube * lp).xyz;\n"
    "        }\n"
    "        float2 curPx = project_pixel(wp, p.camPos.xyz, p.camRight.xyz, p.camUp.xyz, p.camFwd.xyz, p.tanHalfFov, p.aspect, size);\n"
    "        float2 prevPx = project_pixel(prevWp, p.prevCamPos.xyz, p.prevCamRight.xyz, p.prevCamUp.xyz, p.prevCamFwd.xyz, p.tanHalfFov, p.aspect, size);\n"
    "        mv = prevPx - curPx;\n"
    "        uint mIdx = firstHit.instance_id * 12u + firstHit.primitive_id;\n"
    "        reactive = metas[mIdx].reactive;\n"
    "    }\n"
    "\n"
    "    uint rng = (gid.x * 1973u) ^ (gid.y * 9277u) ^ (p.frame * 26699u) ^ 0x9e3779b9u;\n"
    "    float3 accum = float3(0.0f);\n"
    "    intersector<triangle_data, instancing> shadowInter;\n"
    "    shadowInter.assume_geometry_type(geometry_type::triangle);\n"
    "    shadowInter.force_opacity(forced_opacity::opaque);\n"
    "    shadowInter.accept_any_intersection(true);\n"
    "\n"
    "    for (uint s = 0; s < p.spp; ++s) {\n"
    "        float3 ro = primaryRo;\n"
    "        float3 rd = primaryRd;\n"
    "        float3 throughput = float3(1.0f);\n"
    "        for (uint b = 0; b < p.bounces; ++b) {\n"
    "            ray br;\n"
    "            br.origin = ro;\n"
    "            br.direction = rd;\n"
    "            br.min_distance = 0.001f;\n"
    "            br.max_distance = 100.0f;\n"
    "            auto hit = (b == 0u) ? firstHit : inter.intersect(br, tlas, 0xFF);\n"
    "            if (hit.type != intersection_type::triangle) {\n"
    "                accum += throughput * float3(0.04f, 0.05f, 0.08f);\n"
    "                break;\n"
    "            }\n"
    "            uint mIdx = hit.instance_id * 12u + hit.primitive_id;\n"
    "            PTTriMeta meta = metas[mIdx];\n"
    "            float3 hp = ro + rd * hit.distance;\n"
    "            float3 n = normalize((hit.instance_id == 1u) ? (p.curCube * float4(meta.normal.xyz, 0.0f)).xyz : meta.normal.xyz);\n"
    "            if (dot(n, rd) > 0.0f) n = -n;\n"
    "            accum += throughput * meta.emission.xyz;\n"
    "            if (any(meta.emission.xyz > float3(0.0f))) break;\n"
    "\n"
    "            // Direct ceiling area-light sample.\n"
    "            float3 lightPos = float3((rand01(rng) - 0.5f) * 0.7f, 0.985f, (rand01(rng) - 0.5f) * 0.7f);\n"
    "            float3 toL = lightPos - hp;\n"
    "            float dist2 = dot(toL, toL);\n"
    "            float dist = sqrt(dist2);\n"
    "            float3 ldir = toL / max(dist, 1e-4f);\n"
    "            float ndl = max(dot(n, ldir), 0.0f);\n"
    "            if (ndl > 0.0f && ldir.y > 0.0f) {\n"
    "                ray sr;\n"
    "                sr.origin = hp + n * 0.002f;\n"
    "                sr.direction = ldir;\n"
    "                sr.min_distance = 0.001f;\n"
    "                sr.max_distance = max(dist - 0.01f, 0.002f);\n"
    "                auto sh = shadowInter.intersect(sr, tlas, 0xFF);\n"
    "                if (sh.type == intersection_type::none) {\n"
    "                    float geom = (ndl * ldir.y) / max(dist2, 0.05f);\n"
    "                    accum += throughput * meta.albedo.xyz * float3(3.6f, 3.3f, 2.8f) * geom * 0.35f;\n"
    "                }\n"
    "            }\n"
    "\n"
    "            throughput *= meta.albedo.xyz;\n"
    "            ro = hp + n * 0.002f;\n"
    "            if (meta.roughness < 0.25f) {\n"
    "                float3 refl = reflect(rd, n);\n"
    "                rd = normalize(mix(refl, cosine_hemisphere(n, rng), meta.roughness));\n"
    "            } else {\n"
    "                rd = cosine_hemisphere(n, rng);\n"
    "            }\n"
    "        }\n"
    "    }\n"
    "    float3 radiance = accum / float(max(p.spp, 1u));\n"
    "    outColor.write(float4(radiance, 1.0f), gid);\n"
    "    outDepth.write(float4(revDepth, 0.0f, 0.0f, 1.0f), gid);\n"
    "    outMotion.write(float4(mv.x, mv.y, 0.0f, 0.0f), gid);\n"
    "    outReactive.write(float4(reactive, 0.0f, 0.0f, 1.0f), gid);\n"
    "}\n";
}

static BOOL parse_WxH(const char *s, NSUInteger *w, NSUInteger *h) {
    unsigned long lw = 0, lh = 0;
    if (sscanf(s, "%lux%lu", &lw, &lh) != 2 || lw < 64 || lh < 64 || lw > 7680 || lh > 4320) return NO;
    *w = (NSUInteger)lw;
    *h = (NSUInteger)lh;
    return YES;
}

static const char *mode_name(PTMode mode) {
    switch (mode) {
        case PTModeNative: return "native";
        case PTModeApple: return "apple";
        case PTModeFSR3Upscale: return "fsr3-upscale";
        case PTModeFSR3FrameGen: return "fsr3-framegen";
    }
    return "unknown";
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IONBF, 0);
        const char *bundlePath = NULL;
        const char *dumpPrefix = NULL;
        PTMode mode = PTModeFSR3Upscale;
        NSUInteger inW = 1280, inH = 720, outW = 2560, outH = 1440;
        uint32_t frames = 32;
        uint32_t spp = 2;
        uint32_t bounces = 3;
        BOOL useWindow = NO;
        BOOL verifyPSNR = NO;
        BOOL panCamera = NO;
        BOOL reference = NO;

        for (int i = 1; i < argc; ++i) {
            if (!strcmp(argv[i], "--bundle") && i + 1 < argc) {
                bundlePath = argv[++i];
            } else if (!strcmp(argv[i], "--mode") && i + 1 < argc) {
                const char *m = argv[++i];
                if (!strcmp(m, "native")) mode = PTModeNative;
                else if (!strcmp(m, "apple")) mode = PTModeApple;
                else if (!strcmp(m, "fsr3-upscale")) mode = PTModeFSR3Upscale;
                else if (!strcmp(m, "fsr3-framegen")) mode = PTModeFSR3FrameGen;
                else failf("unknown --mode (use native|apple|fsr3-upscale|fsr3-framegen)");
            } else if (!strcmp(argv[i], "--preset") && i + 1 < argc) {
                const char *p = argv[++i];
                if (!strcmp(p, "720p-1440p")) { inW = 1280; inH = 720; outW = 2560; outH = 1440; }
                else if (!strcmp(p, "1080p-4k")) { inW = 1920; inH = 1080; outW = 3840; outH = 2160; }
                else if (!strcmp(p, "smoke")) { inW = 320; inH = 180; outW = 640; outH = 360; }
                else failf("unknown --preset (use 720p-1440p|1080p-4k|smoke)");
            } else if (!strcmp(argv[i], "--input") && i + 1 < argc) {
                require(parse_WxH(argv[++i], &inW, &inH), "invalid --input WxH");
            } else if (!strcmp(argv[i], "--output") && i + 1 < argc) {
                require(parse_WxH(argv[++i], &outW, &outH), "invalid --output WxH");
            } else if (!strcmp(argv[i], "--frames") && i + 1 < argc) {
                frames = (uint32_t)strtoul(argv[++i], NULL, 10);
                require(frames >= 2 && frames <= 1000, "--frames out of range");
            } else if (!strcmp(argv[i], "--spp") && i + 1 < argc) {
                spp = (uint32_t)strtoul(argv[++i], NULL, 10);
                require(spp >= 1 && spp <= 64, "--spp out of range");
            } else if (!strcmp(argv[i], "--bounces") && i + 1 < argc) {
                bounces = (uint32_t)strtoul(argv[++i], NULL, 10);
                require(bounces >= 1 && bounces <= 8, "--bounces out of range");
            } else if (!strcmp(argv[i], "--window")) {
                useWindow = YES;
            } else if (!strcmp(argv[i], "--verify-psnr")) {
                verifyPSNR = YES;
            } else if (!strcmp(argv[i], "--pan")) {
                panCamera = YES;
            } else if (!strcmp(argv[i], "--dump-ppm") && i + 1 < argc) {
                dumpPrefix = argv[++i];
            } else if (!strcmp(argv[i], "--reference")) {
                reference = YES;
            } else {
                fprintf(stderr,
                        "Usage: %s [--bundle PATH] [--mode native|apple|fsr3-upscale|fsr3-framegen]\n"
                        "          [--preset 720p-1440p|1080p-4k|smoke] [--input WxH --output WxH]\n"
                        "          [--frames N] [--spp N] [--bounces N] [--window] [--verify-psnr] [--pan] [--dump-ppm PREFIX]\n",
                        argv[0]);
                return 2;
            }
        }

        if (mode == PTModeNative) {
            inW = outW;
            inH = outH;
        }
        if (!reference) {
            if (mode == PTModeFSR3Upscale || mode == PTModeFSR3FrameGen) {
                setenv("GARNET_METALFX_BACKEND", "fsr3", 1);
                if (mode == PTModeFSR3FrameGen) setenv("GARNET_METALFX_FRAMEGEN", "1", 1);
                else unsetenv("GARNET_METALFX_FRAMEGEN");
            } else {
                setenv("GARNET_METALFX_BACKEND", "apple", 1);
                unsetenv("GARNET_METALFX_FRAMEGEN");
            }
        }

        id<MTLDevice> device = nil;
        if (bundlePath) {
            setenv("RDNA4M_ALLOW", "1", 1);
            NSError *err = nil;
            if (![[NSBundle bundleWithPath:@(bundlePath)] loadAndReturnError:&err]) {
                fprintf(stderr, "PATHTRACER_FX_FAIL: bundle load: %s\n", err.localizedDescription.UTF8String);
                return 1;
            }
            Class cls = objc_getClass("GarnetDevice");
            require(cls != Nil, "GarnetDevice class missing");
            device = create_garnet_device(cls);
        } else {
            device = MTLCreateSystemDefaultDevice();
        }
        require(device != nil, "MTLDevice unavailable");
        if (!reference) {
            for (NSInteger fam = 1001; fam <= 1010; ++fam)
                require(![device supportsFamily:(MTLGPUFamily)fam], "Apple1..10 must remain NO");
        }
        require([device supportsFamily:MTLGPUFamilyMetal3], "MTLGPUFamilyMetal3 required");
        require(device.supportsRaytracing, "device.supportsRaytracing must be YES");

        id<MTLCommandQueue> queue = [device newCommandQueue];
        require(queue != nil, "newCommandQueue failed");

        // Compile inline Metal 3 path tracer kernel.
        MTLCompileOptions *compileOpts = [MTLCompileOptions new];
        compileOpts.languageVersion = MTLLanguageVersion3_0;
        NSError *err = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:pathtracer_msl_source() options:compileOpts error:&err];
        if (!lib) {
            fprintf(stderr, "PATHTRACER_FX_FAIL: MSL compile: %s\n", err.localizedDescription.UTF8String);
            return 1;
        }
        id<MTLComputePipelineState> tracePSO =
            [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"trace_frame"] error:&err];
        require(tracePSO != nil, "trace_frame pipeline failed");

        // Build Cornell room BLAS (12 triangles) and dynamic cube BLAS (12 triangles) + triangle metadata.
        float roomVerts[12 * 3 * 3];
        float cubeVerts[12 * 3 * 3];
        PTTriMeta metas[24];
        memset(metas, 0, sizeof(metas));
        uint32_t rv = 0, rt = 0, cv = 0, ct = 0;

        // Room walls + ceiling area light.
        append_quad(roomVerts, &rv, metas, &rt,
                    simd_make_float3(-1, -1,  1), simd_make_float3( 1, -1,  1),
                    simd_make_float3( 1, -1, -1), simd_make_float3(-1, -1, -1),
                    simd_make_float3(0, 1, 0), simd_make_float3(0.75f, 0.75f, 0.72f), simd_make_float3(0, 0, 0), 0.9f, 0.0f);
        append_quad(roomVerts, &rv, metas, &rt,
                    simd_make_float3(-1,  1, -1), simd_make_float3( 1,  1, -1),
                    simd_make_float3( 1,  1,  1), simd_make_float3(-1,  1,  1),
                    simd_make_float3(0, -1, 0), simd_make_float3(0.75f, 0.75f, 0.72f), simd_make_float3(0, 0, 0), 0.9f, 0.0f);
        append_quad(roomVerts, &rv, metas, &rt,
                    simd_make_float3(-1, -1, -1), simd_make_float3( 1, -1, -1),
                    simd_make_float3( 1,  1, -1), simd_make_float3(-1,  1, -1),
                    simd_make_float3(0, 0, 1), simd_make_float3(0.74f, 0.74f, 0.78f), simd_make_float3(0, 0, 0), 0.85f, 0.0f);
        append_quad(roomVerts, &rv, metas, &rt,
                    simd_make_float3(-1, -1,  1), simd_make_float3(-1, -1, -1),
                    simd_make_float3(-1,  1, -1), simd_make_float3(-1,  1,  1),
                    simd_make_float3(1, 0, 0), simd_make_float3(0.78f, 0.16f, 0.14f), simd_make_float3(0, 0, 0), 0.9f, 0.0f);
        append_quad(roomVerts, &rv, metas, &rt,
                    simd_make_float3( 1, -1, -1), simd_make_float3( 1, -1,  1),
                    simd_make_float3( 1,  1,  1), simd_make_float3( 1,  1, -1),
                    simd_make_float3(-1, 0, 0), simd_make_float3(0.16f, 0.68f, 0.22f), simd_make_float3(0, 0, 0), 0.9f, 0.0f);
        append_quad(roomVerts, &rv, metas, &rt,
                    simd_make_float3(-0.35f, 0.985f, -0.35f), simd_make_float3( 0.35f, 0.985f, -0.35f),
                    simd_make_float3( 0.35f, 0.985f,  0.35f), simd_make_float3(-0.35f, 0.985f,  0.35f),
                    simd_make_float3(0, -1, 0), simd_make_float3(1, 1, 1), simd_make_float3(6.0f, 5.5f, 4.6f), 0.1f, 0.9f);
        require(rt == 12u, "room triangle count mismatch");

        // Dynamic glossy gold/cyan cube centered at origin with half-extent s = 0.32.
        const float s = 0.32f;
        PTTriMeta *cubeMetas = metas + 12;
        append_quad(cubeVerts, &cv, cubeMetas, &ct,
                    simd_make_float3(-s, -s,  s), simd_make_float3( s, -s,  s),
                    simd_make_float3( s,  s,  s), simd_make_float3(-s,  s,  s),
                    simd_make_float3(0, 0, 1), simd_make_float3(0.88f, 0.72f, 0.32f), simd_make_float3(0, 0, 0), 0.15f, 0.65f);
        append_quad(cubeVerts, &cv, cubeMetas, &ct,
                    simd_make_float3( s, -s, -s), simd_make_float3(-s, -s, -s),
                    simd_make_float3(-s,  s, -s), simd_make_float3( s,  s, -s),
                    simd_make_float3(0, 0, -1), simd_make_float3(0.88f, 0.72f, 0.32f), simd_make_float3(0, 0, 0), 0.15f, 0.65f);
        append_quad(cubeVerts, &cv, cubeMetas, &ct,
                    simd_make_float3(-s, -s, -s), simd_make_float3(-s, -s,  s),
                    simd_make_float3(-s,  s,  s), simd_make_float3(-s,  s, -s),
                    simd_make_float3(-1, 0, 0), simd_make_float3(0.32f, 0.75f, 0.88f), simd_make_float3(0, 0, 0), 0.18f, 0.65f);
        append_quad(cubeVerts, &cv, cubeMetas, &ct,
                    simd_make_float3( s, -s,  s), simd_make_float3( s, -s, -s),
                    simd_make_float3( s,  s, -s), simd_make_float3( s,  s,  s),
                    simd_make_float3(1, 0, 0), simd_make_float3(0.32f, 0.75f, 0.88f), simd_make_float3(0, 0, 0), 0.18f, 0.65f);
        append_quad(cubeVerts, &cv, cubeMetas, &ct,
                    simd_make_float3(-s,  s,  s), simd_make_float3( s,  s,  s),
                    simd_make_float3( s,  s, -s), simd_make_float3(-s,  s, -s),
                    simd_make_float3(0, 1, 0), simd_make_float3(0.92f, 0.92f, 0.95f), simd_make_float3(0, 0, 0), 0.12f, 0.65f);
        append_quad(cubeVerts, &cv, cubeMetas, &ct,
                    simd_make_float3(-s, -s, -s), simd_make_float3( s, -s, -s),
                    simd_make_float3( s, -s,  s), simd_make_float3(-s, -s,  s),
                    simd_make_float3(0, -1, 0), simd_make_float3(0.92f, 0.92f, 0.95f), simd_make_float3(0, 0, 0), 0.12f, 0.65f);
        require(ct == 12u, "cube triangle count mismatch");

        id<MTLBuffer> roomBuf = [device newBufferWithBytes:roomVerts length:sizeof(roomVerts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> cubeBuf = [device newBufferWithBytes:cubeVerts length:sizeof(cubeVerts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> metaBuf = [device newBufferWithBytes:metas length:sizeof(metas) options:MTLResourceStorageModeShared];
        require(roomBuf && cubeBuf && metaBuf, "geometry buffer allocation failed");

        MTLAccelerationStructureTriangleGeometryDescriptor *roomGeom = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
        roomGeom.vertexBuffer = roomBuf;
        roomGeom.vertexStride = sizeof(float) * 3;
        roomGeom.triangleCount = 12;
        roomGeom.opaque = YES;
        MTLPrimitiveAccelerationStructureDescriptor *roomDesc = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
        roomDesc.geometryDescriptors = @[ roomGeom ];

        MTLAccelerationStructureTriangleGeometryDescriptor *cubeGeom = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
        cubeGeom.vertexBuffer = cubeBuf;
        cubeGeom.vertexStride = sizeof(float) * 3;
        cubeGeom.triangleCount = 12;
        cubeGeom.opaque = YES;
        MTLPrimitiveAccelerationStructureDescriptor *cubeDesc = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
        cubeDesc.geometryDescriptors = @[ cubeGeom ];

        MTLAccelerationStructureSizes roomSizes = [device accelerationStructureSizesWithDescriptor:roomDesc];
        MTLAccelerationStructureSizes cubeSizes = [device accelerationStructureSizesWithDescriptor:cubeDesc];
        id<MTLAccelerationStructure> roomBlas = [device newAccelerationStructureWithSize:roomSizes.accelerationStructureSize];
        id<MTLAccelerationStructure> cubeBlas = [device newAccelerationStructureWithSize:cubeSizes.accelerationStructureSize];
        id<MTLBuffer> blasScratch = [device newBufferWithLength:MAX(roomSizes.buildScratchBufferSize, cubeSizes.buildScratchBufferSize)
                                                        options:MTLResourceStorageModePrivate];
        require(roomBlas && cubeBlas && blasScratch, "BLAS allocation failed");
        {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLAccelerationStructureCommandEncoder> aenc = [cb accelerationStructureCommandEncoder];
            [aenc buildAccelerationStructure:roomBlas descriptor:roomDesc scratchBuffer:blasScratch scratchBufferOffset:0];
            [aenc endEncoding];
            finish_cb(cb, "build_room_blas");
            cb = [queue commandBuffer];
            aenc = [cb accelerationStructureCommandEncoder];
            [aenc buildAccelerationStructure:cubeBlas descriptor:cubeDesc scratchBuffer:blasScratch scratchBufferOffset:0];
            [aenc endEncoding];
            finish_cb(cb, "build_cube_blas");
        }

        MTLAccelerationStructureInstanceDescriptor insts[2];
        memset(insts, 0, sizeof(insts));
        insts[0].transformationMatrix = pack_4x3(matrix_identity_float4x4);
        insts[0].options = MTLAccelerationStructureInstanceOptionOpaque;
        insts[0].mask = 0xFFu;
        insts[0].accelerationStructureIndex = 0u;
        insts[1].transformationMatrix = pack_4x3(cube_matrix(0));
        insts[1].options = MTLAccelerationStructureInstanceOptionOpaque;
        insts[1].mask = 0xFFu;
        insts[1].accelerationStructureIndex = 1u;

        id<MTLBuffer> instBuf = [device newBufferWithBytes:insts length:sizeof(insts) options:MTLResourceStorageModeShared];
        MTLInstanceAccelerationStructureDescriptor *tlasDesc = [MTLInstanceAccelerationStructureDescriptor descriptor];
        tlasDesc.instancedAccelerationStructures = @[ roomBlas, cubeBlas ];
        tlasDesc.instanceCount = 2;
        tlasDesc.instanceDescriptorBuffer = instBuf;
        tlasDesc.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeDefault;
        MTLAccelerationStructureSizes tlasSizes = [device accelerationStructureSizesWithDescriptor:tlasDesc];
        id<MTLAccelerationStructure> tlas = [device newAccelerationStructureWithSize:tlasSizes.accelerationStructureSize];
        id<MTLBuffer> tlasScratch = [device newBufferWithLength:tlasSizes.buildScratchBufferSize options:MTLResourceStorageModePrivate];
        require(instBuf && tlas && tlasScratch, "TLAS allocation failed");

        // Configure MetalFX temporal scaler and optional frame interpolator.
        id<MTLFXTemporalScaler> temporalScaler = nil;
        id frameInterpolatorObj = nil;
        if (mode != PTModeNative) {
            require([MTLFXTemporalScalerDescriptor supportsDevice:device], "MTLFXTemporalScaler unsupported");
            MTLFXTemporalScalerDescriptor *td = [MTLFXTemporalScalerDescriptor new];
            td.inputWidth = inW;
            td.inputHeight = inH;
            td.outputWidth = outW;
            td.outputHeight = outH;
            td.colorTextureFormat = MTLPixelFormatRGBA16Float;
            td.depthTextureFormat = MTLPixelFormatR32Float;
            td.motionTextureFormat = MTLPixelFormatRG16Float;
            td.outputTextureFormat = MTLPixelFormatRGBA16Float;
            td.autoExposureEnabled = YES;
            if (@available(macOS 14.4, *)) {
                td.reactiveMaskTextureEnabled = YES;
                td.reactiveMaskTextureFormat = MTLPixelFormatR8Unorm;
            }
            temporalScaler = [td newTemporalScalerWithDevice:device];
            require(temporalScaler != nil, "newTemporalScalerWithDevice failed");
            temporalScaler.depthReversed = YES;
            temporalScaler.motionVectorScaleX = 1.0f;
            temporalScaler.motionVectorScaleY = 1.0f;
        }
        if (mode == PTModeFSR3FrameGen) {
            if (@available(macOS 26.0, *)) {
                require([MTLFXFrameInterpolatorDescriptor supportsDevice:device], "MTLFXFrameInterpolator unsupported");
                MTLFXFrameInterpolatorDescriptor *fd = [MTLFXFrameInterpolatorDescriptor new];
                fd.inputWidth = inW;
                fd.inputHeight = inH;
                fd.outputWidth = outW;
                fd.outputHeight = outH;
                fd.colorTextureFormat = MTLPixelFormatRGBA16Float;
                fd.outputTextureFormat = MTLPixelFormatRGBA16Float;
                fd.depthTextureFormat = MTLPixelFormatR32Float;
                fd.motionTextureFormat = MTLPixelFormatRG16Float;
                id<MTLFXFrameInterpolator> fi = [fd newFrameInterpolatorWithDevice:device];
                require(fi != nil, "newFrameInterpolatorWithDevice failed");
                fi.depthReversed = YES;
                fi.motionVectorScaleX = 1.0f;
                fi.motionVectorScaleY = 1.0f;
                fi.deltaTime = 1.0f / 60.0f;
                fi.nearPlane = 0.1f;
                fi.farPlane = 100.0f;
                fi.fieldOfView = 50.0f;
                fi.aspectRatio = (float)inW / (float)inH;
                frameInterpolatorObj = fi;
            } else {
                failf("fsr3-framegen requires macOS 26.0+");
            }
        }

        // Allocate render + upscaled + interpolated textures.
        const MTLTextureUsage rwUsage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> colorTex = make_tex(device, MTLPixelFormatRGBA16Float, inW, inH, rwUsage);
        id<MTLTexture> depthTex = make_tex(device, MTLPixelFormatR32Float, inW, inH, rwUsage);
        id<MTLTexture> motionTex = make_tex(device, MTLPixelFormatRG16Float, inW, inH, rwUsage);
        id<MTLTexture> reactiveTex = make_tex(device, MTLPixelFormatR8Unorm, inW, inH, rwUsage);
        id<MTLTexture> upscaled[2] = {
            make_tex(device, MTLPixelFormatRGBA16Float, outW, outH, rwUsage),
            make_tex(device, MTLPixelFormatRGBA16Float, outW, outH, rwUsage),
        };
        id<MTLTexture> interpTex = (mode == PTModeFSR3FrameGen)
            ? make_tex(device, MTLPixelFormatRGBA16Float, outW, outH, rwUsage)
            : nil;
        id<MTLFence> fence = [device newFence];
        require(fence != nil, "newFence failed");

        // Optional window presentation for interactive VNC / 2x cadence inspection.
        NSWindow *window = nil;
        CAMetalLayer *layer = nil;
        uint64_t displayPeriodNs = NSEC_PER_SEC / 60u;
        uint64_t lastRealTargetNs = 0;
        if (useWindow) {
            [NSApplication sharedApplication];
            [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
            [NSApp finishLaunching];
            NSUInteger winW = outW > 1280 ? 1280 : outW;
            NSUInteger winH = outH > 720 ? 720 : outH;
            window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, (CGFloat)winW, (CGFloat)winH)
                                                 styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                                   backing:NSBackingStoreBuffered
                                                     defer:NO];
            window.title = [NSString stringWithFormat:@"Garnet Path Tracer (%s)", mode_name(mode)];
            layer = [CAMetalLayer layer];
            layer.device = device;
            layer.pixelFormat = MTLPixelFormatRGBA16Float;
            layer.framebufferOnly = NO;
            layer.drawableSize = CGSizeMake((CGFloat)outW, (CGFloat)outH);
            layer.maximumDrawableCount = 3;
            window.contentView.layer = layer;
            window.contentView.wantsLayer = YES;
            [window center];
            [window makeKeyAndOrderFront:nil];
            NSInteger refresh = window.screen.maximumFramesPerSecond;
            if (refresh > 0) displayPeriodNs = NSEC_PER_SEC / (uint64_t)refresh;
        }

        /* --pan slides the camera sideways, which moves the whole image and not just the cube. */
        simd_float4 (^cameraAt)(float) = ^simd_float4(float sceneFrame) {
            return simd_make_float4(panCamera ? 0.02f * (sceneFrame - 0.5f * (float)frames) : 0.0f, 0.0f, 2.55f, 1.0f);
        };
        const simd_float4 camRight = simd_make_float4(1.0f, 0.0f, 0.0f, 0.0f);
        const simd_float4 camUp = simd_make_float4(0.0f, 1.0f, 0.0f, 0.0f);
        const simd_float4 camFwd = simd_make_float4(0.0f, 0.0f, -1.0f, 0.0f);
        const float tanHalfFov = tanf(25.0f * (3.14159265358979323846f / 180.0f));
        const uint32_t warmup = frames > 6 ? 4 : 1;

        double sumRtMs = 0.0, sumFxMs = 0.0, sumTotalMs = 0.0;
        uint32_t measured = 0;
        uint32_t presentedInterp = 0;
        simd_float4x4 prevCubeM = cube_matrix(0);
        NSUInteger lastOutIdx = 0;
        id<MTLCommandBuffer> lastPresentCb = nil;

        for (uint32_t f = 0; f < frames; ++f) @autoreleasepool {
            const simd_float4x4 curCubeM = cube_matrix(f);
            MTLAccelerationStructureInstanceDescriptor *instPtr = (MTLAccelerationStructureInstanceDescriptor *)instBuf.contents;
            instPtr[1].transformationMatrix = pack_4x3(curCubeM);

            const float jx = (mode == PTModeNative) ? 0.0f : halton(f + 1u, 2u);
            const float jy = (mode == PTModeNative) ? 0.0f : halton(f + 1u, 3u);
            PTParams params = {
                .width = (uint32_t)inW, .height = (uint32_t)inH, .frame = f, .spp = spp, .bounces = bounces,
                .jitterX = jx, .jitterY = jy, .tanHalfFov = tanHalfFov, .aspect = (float)inW / (float)inH,
                .nearPlane = 0.1f,
                .camPos = cameraAt(f), .camRight = camRight, .camUp = camUp, .camFwd = camFwd,
                .prevCamPos = cameraAt(f ? f - 1u : 0u), .prevCamRight = camRight, .prevCamUp = camUp, .prevCamFwd = camFwd,
                .curCube = curCubeM, .invCurCube = simd_inverse(curCubeM), .prevCube = prevCubeM,
            };

            const NSUInteger currIdx = f & 1u;
            const NSUInteger prevIdx = (f + 1u) & 1u;
            lastOutIdx = currIdx;

            const CFTimeInterval tStart = CACurrentMediaTime();
            // Step A: Rebuild TLAS + trace rays.
            id<MTLCommandBuffer> rtCb = [queue commandBuffer];
            id<MTLAccelerationStructureCommandEncoder> aenc = [rtCb accelerationStructureCommandEncoder];
            [aenc buildAccelerationStructure:tlas descriptor:tlasDesc scratchBuffer:tlasScratch scratchBufferOffset:0];
            [aenc endEncoding];

            id<MTLComputeCommandEncoder> cenc = [rtCb computeCommandEncoder];
            [cenc setComputePipelineState:tracePSO];
            [cenc useResource:roomBlas usage:MTLResourceUsageRead];
            [cenc useResource:cubeBlas usage:MTLResourceUsageRead];
            [cenc setAccelerationStructure:tlas atBufferIndex:0];
            [cenc setBytes:&params length:sizeof(params) atIndex:1];
            [cenc setBuffer:metaBuf offset:0 atIndex:2];
            [cenc setTexture:(mode == PTModeNative ? upscaled[currIdx] : colorTex) atIndex:0];
            [cenc setTexture:depthTex atIndex:1];
            [cenc setTexture:motionTex atIndex:2];
            [cenc setTexture:reactiveTex atIndex:3];
            MTLSize tg = MTLSizeMake(16, 16, 1);
            MTLSize grid = MTLSizeMake((inW + tg.width - 1) / tg.width, (inH + tg.height - 1) / tg.height, 1);
            [cenc dispatchThreadgroups:grid threadsPerThreadgroup:tg];
            if (mode != PTModeNative) [cenc updateFence:fence];
            [cenc endEncoding];

            const CFTimeInterval tFxStart = CACurrentMediaTime();
            if (mode == PTModeNative) {
                finish_cb(rtCb, "pathtrace_native");
            } else {
                // Keep RT and MetalFX in one command buffer connected via fence for zero-copy execution.
                temporalScaler.colorTexture = colorTex;
                temporalScaler.depthTexture = depthTex;
                temporalScaler.motionTexture = motionTex;
                if (@available(macOS 14.4, *)) temporalScaler.reactiveMaskTexture = reactiveTex;
                temporalScaler.outputTexture = upscaled[currIdx];
                temporalScaler.jitterOffsetX = jx;
                temporalScaler.jitterOffsetY = jy;
                temporalScaler.reset = (f == 0);
                temporalScaler.fence = fence;
                [temporalScaler encodeToCommandBuffer:rtCb];

                if (mode == PTModeFSR3FrameGen) {
                    if (@available(macOS 26.0, *)) {
                        id<MTLFXFrameInterpolator> fi = (id<MTLFXFrameInterpolator>)frameInterpolatorObj;
                        fi.prevColorTexture = (f == 0) ? upscaled[currIdx] : upscaled[prevIdx];
                        fi.colorTexture = upscaled[currIdx];
                        fi.depthTexture = depthTex;
                        fi.motionTexture = motionTex;
                        fi.outputTexture = interpTex;
                        fi.jitterOffsetX = jx;
                        fi.jitterOffsetY = jy;
                        fi.shouldResetHistory = (f == 0);
                        fi.fence = fence;
                        [fi encodeToCommandBuffer:rtCb];
                    }
                }
                finish_cb(rtCb, "pathtrace_and_fx");
            }
            const CFTimeInterval tEnd = CACurrentMediaTime();

            if (useWindow && layer) {
                // Present one drawable at a time so the 3-drawable CAMetalLayer pool never
                // starves, and route timed presents through the command buffer.
                if (mode == PTModeFSR3FrameGen && f > 0) {
                    const uint64_t readyNs = (uint64_t)(CACurrentMediaTime() * (double)NSEC_PER_SEC);
                    garnet_fx_presents presents = {0, 0};
                    const bool scheduled = garnet_fx_schedule(lastRealTargetNs, readyNs, displayPeriodNs, true, &presents);
                    if (scheduled && presents.interpolated) {
                        @autoreleasepool {
                            id<CAMetalDrawable> dMid = [layer nextDrawable];
                            if (dMid) {
                                id<MTLCommandBuffer> pcbMid = [queue commandBuffer];
                                id<MTLBlitCommandEncoder> blit = [pcbMid blitCommandEncoder];
                                [blit copyFromTexture:interpTex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                                           sourceSize:MTLSizeMake(outW, outH, 1) toTexture:dMid.texture destinationSlice:0
                                     destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
                                [blit endEncoding];
                                [pcbMid presentDrawable:dMid atTime:(CFTimeInterval)presents.interpolated / (CFTimeInterval)NSEC_PER_SEC];
                                [pcbMid commit];
                                lastPresentCb = pcbMid;
                                ++presentedInterp;
                            }
                        }
                    }
                    @autoreleasepool {
                        id<CAMetalDrawable> dReal = [layer nextDrawable];
                        if (dReal) {
                            id<MTLCommandBuffer> pcbReal = [queue commandBuffer];
                            id<MTLBlitCommandEncoder> blit = [pcbReal blitCommandEncoder];
                            [blit copyFromTexture:upscaled[currIdx] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                                       sourceSize:MTLSizeMake(outW, outH, 1) toTexture:dReal.texture destinationSlice:0
                                 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
                            [blit endEncoding];
                            if (scheduled && presents.real) {
                                [pcbReal presentDrawable:dReal atTime:(CFTimeInterval)presents.real / (CFTimeInterval)NSEC_PER_SEC];
                                lastRealTargetNs = presents.real;
                            } else {
                                [pcbReal presentDrawable:dReal];
                                lastRealTargetNs = readyNs;
                            }
                            [pcbReal commit];
                            lastPresentCb = pcbReal;
                        }
                    }
                } else {
                    @autoreleasepool {
                        id<CAMetalDrawable> dReal = [layer nextDrawable];
                        if (dReal) {
                            id<MTLCommandBuffer> pcb = [queue commandBuffer];
                            id<MTLBlitCommandEncoder> blit = [pcb blitCommandEncoder];
                            [blit copyFromTexture:upscaled[currIdx] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                                       sourceSize:MTLSizeMake(outW, outH, 1) toTexture:dReal.texture destinationSlice:0
                                 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
                            [blit endEncoding];
                            [pcb presentDrawable:dReal];
                            [pcb commit];
                            lastPresentCb = pcb;
                            lastRealTargetNs = (uint64_t)(CACurrentMediaTime() * (double)NSEC_PER_SEC);
                        }
                    }
                }
                NSEvent *ev = nil;
                while ((ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                                untilDate:nil
                                                   inMode:NSDefaultRunLoopMode
                                                  dequeue:YES]) != nil) {
                    [NSApp sendEvent:ev];
                }
            }

            if (f >= warmup) {
                double totalMs = (tEnd - tStart) * 1000.0;
                double rtEncodeMs = (tFxStart - tStart) * 1000.0;
                sumRtMs += rtEncodeMs;
                sumFxMs += (totalMs - rtEncodeMs);
                sumTotalMs += totalMs;
                ++measured;
            }
            prevCubeM = curCubeM;
        }
        if (lastPresentCb) {
            [lastPresentCb waitUntilCompleted];
            require(lastPresentCb.status == MTLCommandBufferStatusCompleted, "final present command buffer failed");
        }

        // Read back final output for finiteness + optional PSNR + optional PPM dumps.
        float *finalRGB = readback_rgba16f(device, queue, upscaled[lastOutIdx]);
        float *interpRGB = (mode == PTModeFSR3FrameGen && interpTex) ? readback_rgba16f(device, queue, interpTex) : NULL;
        double psnrDb = -1.0, interpPsnrDb = -1.0; /* -1: not measured */

        if (verifyPSNR || dumpPrefix) {
            // Render unjittered native-res ground truth; the noise seed stays the same for every scene time.
            const uint32_t lastFrame = frames - 1u;
            float *(^renderTruth)(float) = ^float *(float sceneFrame) {
                const simd_float4x4 curCubeM = cube_matrix(sceneFrame);
                MTLAccelerationStructureInstanceDescriptor *instPtr = (MTLAccelerationStructureInstanceDescriptor *)instBuf.contents;
                instPtr[1].transformationMatrix = pack_4x3(curCubeM);
                PTParams gtParams = {
                    .width = (uint32_t)outW, .height = (uint32_t)outH, .frame = lastFrame,
                    .spp = MAX(spp, 32u), .bounces = bounces,
                    .jitterX = 0.0f, .jitterY = 0.0f, .tanHalfFov = tanHalfFov, .aspect = (float)outW / (float)outH,
                    .nearPlane = 0.1f,
                    .camPos = cameraAt(sceneFrame), .camRight = camRight, .camUp = camUp, .camFwd = camFwd,
                    .prevCamPos = cameraAt(sceneFrame), .prevCamRight = camRight, .prevCamUp = camUp, .prevCamFwd = camFwd,
                    .curCube = curCubeM, .invCurCube = simd_inverse(curCubeM), .prevCube = curCubeM,
                };
                id<MTLTexture> gtColor = make_tex(device, MTLPixelFormatRGBA16Float, outW, outH, rwUsage);
                id<MTLTexture> gtDepth = make_tex(device, MTLPixelFormatR32Float, outW, outH, rwUsage);
                id<MTLTexture> gtMotion = make_tex(device, MTLPixelFormatRG16Float, outW, outH, rwUsage);
                id<MTLTexture> gtReact = make_tex(device, MTLPixelFormatR8Unorm, outW, outH, rwUsage);
                id<MTLCommandBuffer> gtCb = [queue commandBuffer];
                id<MTLAccelerationStructureCommandEncoder> aenc = [gtCb accelerationStructureCommandEncoder];
                [aenc buildAccelerationStructure:tlas descriptor:tlasDesc scratchBuffer:tlasScratch scratchBufferOffset:0];
                [aenc endEncoding];
                id<MTLComputeCommandEncoder> cenc = [gtCb computeCommandEncoder];
                [cenc setComputePipelineState:tracePSO];
                [cenc useResource:roomBlas usage:MTLResourceUsageRead];
                [cenc useResource:cubeBlas usage:MTLResourceUsageRead];
                [cenc setAccelerationStructure:tlas atBufferIndex:0];
                [cenc setBytes:&gtParams length:sizeof(gtParams) atIndex:1];
                [cenc setBuffer:metaBuf offset:0 atIndex:2];
                [cenc setTexture:gtColor atIndex:0];
                [cenc setTexture:gtDepth atIndex:1];
                [cenc setTexture:gtMotion atIndex:2];
                [cenc setTexture:gtReact atIndex:3];
                MTLSize tg = MTLSizeMake(16, 16, 1);
                MTLSize grid = MTLSizeMake((outW + tg.width - 1) / tg.width, (outH + tg.height - 1) / tg.height, 1);
                [cenc dispatchThreadgroups:grid threadsPerThreadgroup:tg];
                [cenc endEncoding];
                finish_cb(gtCb, "pathtrace_gt");

                return readback_rgba16f(device, queue, gtColor);
            };

            float *gtRGB = renderTruth((float)lastFrame);
            if (verifyPSNR) {
                psnrDb = tonemapped_psnr(finalRGB, gtRGB, outW, outH);
                require(psnrDb >= 14.0, "path tracer upscaled PSNR below floor");
                if (interpRGB && lastFrame > 0u) {
                    /* Judge the generated frame against the scene halfway between the two real frames,
                     * and only where it moved: elsewhere a copy of either real frame scores the same. */
                    float *gtPrev = renderTruth((float)lastFrame - 1.0f);
                    float *gtMid = renderTruth((float)lastFrame - 0.5f);
                    float *prevRGB = readback_rgba16f(device, queue, upscaled[lastOutIdx ^ 1u]);
                    size_t moved = 0;
                    interpPsnrDb = moving_psnr(interpRGB, gtMid, gtPrev, gtRGB, outW, outH, &moved);
                    const double curDb = moving_psnr(finalRGB, gtMid, gtPrev, gtRGB, outW, outH, &moved);
                    const double prevDb = moving_psnr(prevRGB, gtMid, gtPrev, gtRGB, outW, outH, &moved);
                    float *blend = malloc(sizeof(float) * 3u * outW * outH);
                    require(blend != NULL, "blend allocation failed");
                    for (size_t i = 0; i < 3u * (size_t)outW * outH; ++i) blend[i] = 0.5f * (finalRGB[i] + prevRGB[i]);
                    const double blendDb = moving_psnr(blend, gtMid, gtPrev, gtRGB, outW, outH, &moved);
                    free(blend);
                    printf("INTERPOLATION moving_pixels=%zu interp_vs_mid=%.2f blend_vs_mid=%.2f current_vs_mid=%.2f previous_vs_mid=%.2f "
                           "interp_vs_current=%.2f interp_vs_previous=%.2f current_vs_previous=%.2f\n",
                           moved, interpPsnrDb, blendDb, curDb, prevDb,
                           moving_psnr(interpRGB, finalRGB, gtPrev, gtRGB, outW, outH, &moved),
                           moving_psnr(interpRGB, prevRGB, gtPrev, gtRGB, outW, outH, &moved),
                           moving_psnr(finalRGB, prevRGB, gtPrev, gtRGB, outW, outH, &moved));
                    free(gtPrev);
                    free(gtMid);
                    free(prevRGB);
                    require(moved > 1000u, "nothing moved in the reference images: the rotating cube is missing");
                    require(interpPsnrDb > curDb && interpPsnrDb > prevDb && interpPsnrDb > blendDb,
                            "interpolated frame is no closer to the halfway scene than a real frame or a blend");
                }
            }
            if (dumpPrefix) {
                char pathBuf[512];
                snprintf(pathBuf, sizeof(pathBuf), "%s-%s-final.ppm", dumpPrefix, mode_name(mode));
                write_ppm(pathBuf, finalRGB, outW, outH);
                snprintf(pathBuf, sizeof(pathBuf), "%s-%s-gt.ppm", dumpPrefix, mode_name(mode));
                write_ppm(pathBuf, gtRGB, outW, outH);
                if (interpRGB) {
                    snprintf(pathBuf, sizeof(pathBuf), "%s-%s-interp.ppm", dumpPrefix, mode_name(mode));
                    write_ppm(pathBuf, interpRGB, outW, outH);
                }
            }
            free(gtRGB);
        }

        if (window) [window orderOut:nil];

        const double avgTotal = measured ? (sumTotalMs / (double)measured) : 0.0;
        const double avgRtEnc = measured ? (sumRtMs / (double)measured) : 0.0;
        const double avgExec = measured ? (sumFxMs / (double)measured) : 0.0;
        const double renderFps = avgTotal > 0.0 ? (1000.0 / avgTotal) : 0.0;
        const double effectiveFps = (mode == PTModeFSR3FrameGen) ? (renderFps * 2.0) : renderFps;
        printf("PATHTRACER_FX_RESULT device=%s mode=%s input=%lux%lu output=%lux%lu frames=%u spp=%u "
               "encode_ms=%.3f exec_ms=%.3f total_ms=%.3f render_fps=%.1f effective_fps=%.1f interp_presented=%u psnr_db=%.2f interp_psnr_db=%.2f\n",
               device.name.UTF8String, mode_name(mode),
               (unsigned long)inW, (unsigned long)inH, (unsigned long)outW, (unsigned long)outH,
               frames, spp, avgRtEnc, avgExec, avgTotal, renderFps, effectiveFps, presentedInterp, psnrDb, interpPsnrDb);

        free(finalRGB);
        free(interpRGB);
        puts("PATHTRACER_FX_PASS");
        return 0;
    }
}
