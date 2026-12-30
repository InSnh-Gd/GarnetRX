/*
 * Live JPEG 5.0 decode check. Needs a Garnet GPU; run as root on the target:
 *   make -C src/garnet-vt/tests jpeg-live && sudo "$BUILD/test-jpeg-live"
 * ImageIO writes the JPEG and decodes it in software; the GPU decodes the same bytes and both
 * results must agree. A second case hands the kernel a command buffer that fails validation.
 */
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <ImageIO/ImageIO.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "GarnetNativeABI.h"
#include "garnet_vt_jpeg.h"

struct buffer { uint64_t va; uint8_t *cpu; uint64_t size; };

static io_connect_t gConn;
static uint32_t gCtx;
static uint64_t gNextVa;
static int gFailures;

static void check(bool ok, const char *what) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++gFailures;
}

static bool open_session(void) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("GarnetDriver"));
    if (!svc) return false;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), RDNA4N_UC_TYPE, &gConn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) return false;
    const uint64_t hello[2] = { RDNA4N_ABI_VERSION, RDNA4N_HELLO_F_MINOR };
    uint64_t out[4] = { 0 };
    uint32_t n = 4;
    return IOConnectCallScalarMethod(gConn, RDNA4N_SEL_HELLO, hello, 2, out, &n) == KERN_SUCCESS;
}

static bool make_buffer(uint64_t bytes, struct buffer *b) {
    const struct rdna4n_gem_create_in in = {
        (bytes + 65535ull) & ~65535ull, 65536ull, RDNA4N_GEM_DOMAIN_VRAM, RDNA4N_GEM_CPU_ACCESS_REQUIRED };
    uint64_t out[4] = { 0 };
    uint32_t n = 4;
    if (IOConnectCallMethod(gConn, RDNA4N_SEL_BOCREATE, NULL, 0, &in, sizeof(in), out, &n, NULL, NULL) != KERN_SUCCESS) {
        return false;
    }
    b->size = in.bo_size;
    b->va = gNextVa;
    gNextVa += (in.bo_size + 0x1fffffull) & ~0x1fffffull;
    const struct rdna4n_gem_va va = {
        .handle = (uint32_t)out[0], .operation = RDNA4N_VA_OP_MAP,
        .flags = RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE | RDNA4N_VM_PAGE_EXECUTABLE,
        .va_address = b->va, .map_size = in.bo_size };
    if (IOConnectCallStructMethod(gConn, RDNA4N_SEL_GEMVA, &va, sizeof(va), NULL, NULL) != KERN_SUCCESS) return false;
    mach_vm_address_t addr = 0;
    mach_vm_size_t size = 0;
    if (IOConnectMapMemory64(gConn, (uint32_t)out[0], mach_task_self(), &addr, &size, kIOMapAnywhere) != KERN_SUCCESS) {
        return false;
    }
    b->cpu = (uint8_t *)addr;
    return true;
}

static kern_return_t submit(uint64_t ibVa, size_t dwords, uint64_t *seq) {
    struct { struct rdna4n_cs_in hdr; struct rdna4n_cs_ib ib; } cs;
    memset(&cs, 0, sizeof(cs));
    cs.hdr.abi = RDNA4N_ABI_VERSION;
    cs.hdr.ctx_id = gCtx;
    cs.hdr.num_ibs = 1;
    cs.ib.va_start = ibVa;
    cs.ib.ib_bytes = (uint32_t)(dwords * 4u);
    cs.ib.ip_type = RDNA4N_HW_IP_VCN_JPEG;
    uint32_t n = 1;
    __sync_synchronize();
    return IOConnectCallMethod(gConn, RDNA4N_SEL_SUBMIT, NULL, 0, &cs, sizeof(cs), seq, &n, NULL, NULL);
}

static bool wait_done(uint64_t seq) {
    const uint64_t in[3] = { seq, 1000000000ull, 0 };
    uint64_t out[3] = { 1, 0, 0 };
    uint32_t n = 3;
    const kern_return_t kr = IOConnectCallScalarMethod(gConn, RDNA4N_SEL_WAITSEQ, in, 3, out, &n);
    if (kr != KERN_SUCCESS || out[0] != 0) printf("  wait kr=%#x busy=%llu retired=%#llx\n", kr, out[0], out[1]);
    return kr == KERN_SUCCESS && out[0] == 0;
}

static CGContextRef bitmap(size_t w, size_t h, bool gray, void *data) {
    CGColorSpaceRef cs = gray ? CGColorSpaceCreateDeviceGray() : CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(data, w, h, 8, gray ? w : w * 4, cs,
                                             gray ? kCGImageAlphaNone : kCGImageAlphaNoneSkipLast);
    CGColorSpaceRelease(cs);
    return ctx;
}

static CFDataRef encode(size_t w, size_t h, bool gray) {
    const size_t bpp = gray ? 1 : 4;
    uint8_t *px = calloc(w * h, bpp);
    for (size_t y = 0; y < h; ++y) {
        for (size_t x = 0; x < w; ++x) {
            const double wave = 0.5 + 0.5 * sin((double)x * 0.02) * cos((double)y * 0.015);
            uint8_t *p = px + (y * w + x) * bpp;
            p[0] = (uint8_t)(255.0 * wave);
            if (!gray) { p[1] = (uint8_t)(255u * x / w); p[2] = (uint8_t)(255u * y / h); p[3] = 255; }
        }
    }
    CGContextRef ctx = bitmap(w, h, gray, px);
    CGImageRef img = CGBitmapContextCreateImage(ctx);
    CFMutableDataRef out = CFDataCreateMutable(NULL, 0);
    CGImageDestinationRef dst = CGImageDestinationCreateWithData(out, CFSTR("public.jpeg"), 1, NULL);
    const double q = 0.6;
    CFNumberRef quality = CFNumberCreate(NULL, kCFNumberDoubleType, &q);
    const void *key = kCGImageDestinationLossyCompressionQuality, *value = quality;
    CFDictionaryRef opt = CFDictionaryCreate(NULL, &key, &value, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CGImageDestinationAddImage(dst, img, opt);
    const bool ok = CGImageDestinationFinalize(dst);
    CFRelease(opt); CFRelease(quality); CFRelease(dst); CGImageRelease(img); CGContextRelease(ctx); free(px);
    if (!ok) { CFRelease(out); return NULL; }
    return out;
}

static uint8_t *software_decode(CFDataRef jpeg, size_t w, size_t h, bool gray) {
    uint8_t *px = calloc(w * h, gray ? 1 : 4);
    CGImageSourceRef src = CGImageSourceCreateWithData(jpeg, NULL);
    CGImageRef img = CGImageSourceCreateImageAtIndex(src, 0, NULL);
    CGContextRef ctx = bitmap(w, h, gray, px);
    CGContextDrawImage(ctx, CGRectMake(0, 0, w, h), img);
    CGContextRelease(ctx); CGImageRelease(img); CFRelease(src);
    return px;
}

static double clamp255(double v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

static double psnr(const uint8_t *ref, const uint8_t *hw, const struct garnet_vt_jpeg_plan *p, size_t w, size_t h, bool gray) {
    double sum = 0;
    for (size_t y = 0; y < h; ++y) {
        for (size_t x = 0; x < w; ++x) {
            const double Y = hw[p->planeOffset[0] + y * p->planePitch[0] + x];
            if (gray) { const double d = Y - ref[y * w + x]; sum += 3 * d * d; continue; }
            const uint8_t *uv = hw + p->planeOffset[1] + (y / 2) * p->planePitch[1] + (x / 2) * 2;
            const double cb = uv[0] - 128.0, cr = uv[1] - 128.0;
            const double rgb[3] = { clamp255(Y + 1.402 * cr), clamp255(Y - 0.344136 * cb - 0.714136 * cr), clamp255(Y + 1.772 * cb) };
            for (int c = 0; c < 3; ++c) { const double d = rgb[c] - ref[(y * w + x) * 4 + c]; sum += d * d; }
        }
    }
    const double mse = sum / (3.0 * (double)(w * h));
    return mse == 0 ? 99 : 10 * log10(255.0 * 255.0 / mse);
}

static void decode_case(size_t w, size_t h, bool gray, int repeats) {
    char name[96];
    CFDataRef jpeg = encode(w, h, gray);
    const size_t bytes = (size_t)CFDataGetLength(jpeg);
    struct garnet_vt_jpeg_submit_plan sp;
    struct buffer bs, ib, out;
    enum garnet_vt_jpeg_status st = garnet_vt_jpeg_prepare_decode(CFDataGetBytePtr(jpeg), bytes, false,
        GARNET_VT_JPEG_FMT_NATIVE_YUV, 0, NULL, 0x100000, 0x200000, &sp);
    snprintf(name, sizeof(name), "%zux%zu %s: parsed (status %d, sampling %d)", w, h, gray ? "gray" : "4:2:0", st, sp.info.subsampling);
    const bool usable = st == GARNET_VT_JPEG_OK &&
        sp.info.subsampling == (gray ? GARNET_VT_JPEG_SUBSAMPLING_400 : GARNET_VT_JPEG_SUBSAMPLING_420);
    check(usable, name);
    if (!usable || !make_buffer(bytes + GARNET_VT_JPEG_BITSTREAM_ALIGN, &bs) || !make_buffer(4096, &ib) || !make_buffer(sp.plan.totalOutputBytes, &out)) {
        if (usable) check(false, "buffers");
        CFRelease(jpeg);
        return;
    }
    memset(bs.cpu, 0, bs.size);
    memcpy(bs.cpu, CFDataGetBytePtr(jpeg), bytes);
    memset(out.cpu, 0x5a, sp.plan.totalOutputBytes);
    st = garnet_vt_jpeg_prepare_decode(CFDataGetBytePtr(jpeg), bytes, false, GARNET_VT_JPEG_FMT_NATIVE_YUV, 0, NULL, bs.va, out.va, &sp);
    memcpy(ib.cpu, sp.ibWords, sp.ibDwords * 4);

    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    bool ok = st == GARNET_VT_JPEG_OK;
    for (int i = 0; i < repeats && ok; ++i) {
        uint64_t seq = 0;
        const kern_return_t kr = submit(ib.va, sp.ibDwords, &seq);
        if (kr != KERN_SUCCESS) printf("  submit kr=%#x\n", kr);
        ok = kr == KERN_SUCCESS && wait_done(seq);
    }
    clock_gettime(CLOCK_MONOTONIC, &b);
    const double ms = ((double)(b.tv_sec - a.tv_sec) * 1e3 + (double)(b.tv_nsec - a.tv_nsec) / 1e6) / repeats;
    uint8_t *hw = malloc(sp.plan.totalOutputBytes);
    memcpy(hw, out.cpu, sp.plan.totalOutputBytes);
    uint8_t *ref = software_decode(jpeg, w, h, gray);
    const double db = psnr(ref, hw, &sp.plan, w, h, gray);
    snprintf(name, sizeof(name), "%zux%zu %s: %d decodes, %.2f ms each, PSNR %.1f dB vs ImageIO", w, h, gray ? "gray" : "4:2:0", repeats, ms, db);
    check(ok && db > 35.0, name);
    free(hw); free(ref); CFRelease(jpeg);
}

int main(void) {
    if (!open_session()) { fprintf(stderr, "no Garnet session (run as root)\n"); return 2; }
    struct rdna4n_info info;
    size_t size = sizeof(info);
    uint64_t words[16];
    uint32_t n = 16;
    memset(&info, 0, sizeof(info));
    if (IOConnectCallMethod(gConn, RDNA4N_SEL_QUERYINFO, NULL, 0, NULL, 0, words, &n, &info, &size) != KERN_SUCCESS) {
        n = 0;
        size = sizeof(info);
        if (IOConnectCallMethod(gConn, RDNA4N_SEL_QUERYINFO, NULL, 0, NULL, 0, NULL, NULL, &info, &size) != KERN_SUCCESS) return 2;
    }
    gNextVa = (info.va_low_first + 0x1fffffffull) & ~0x1fffffffull;
    const struct rdna4n_ctx in = { .op = RDNA4N_CTX_OP_ALLOC };
    struct rdna4n_ctx out;
    size = sizeof(out);
    if (IOConnectCallStructMethod(gConn, RDNA4N_SEL_CTX, &in, sizeof(in), &out, &size) != KERN_SUCCESS) return 2;
    gCtx = out.op; /* like the DRM union, the new id comes back in the first word */

    const bool cap = (info.flags & RDNA4N_CAP_VCN_JPEG) != 0u;
    check(cap, "kernel reports a working JPEG engine");
    if (cap) {
        decode_case(640, 480, true, 3);
        decode_case(1920, 1088, false, 200);
        decode_case(4096, 2160, false, 20);
        struct buffer bad;
        uint64_t seq = 0;
        if (make_buffer(4096, &bad)) {
            memset(bad.cpu, 0, 4096);
            check(submit(bad.va, 64, &seq) != KERN_SUCCESS, "unvalidated command buffer is refused");
        }
    }
    IOServiceClose(gConn);
    printf("%d failures\n", gFailures);
    return gFailures ? 1 : 0;
}
