/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Host ASan+UBSan verification suite for Garnet's pure-native GFX12 IOSurface
 * scanout planner, Issue #21 / WindowServer safety invariants, GarnetGLDrawable
 * / garnet_glir_bridge handoff seam, and install-time read-only NMAIRPK1 shader
 * pack loader with Seatbelt sandbox fallback.
 */
#if __has_include("garnet_mesa_abi_flags.h")
#include "garnet_mesa_abi_flags.h"
#endif

#include "native/gm_native_cache.h"
#include "native/gm_native_iosurface.h"
#include "native/gm_native_mem.h"
#include "native/gm_native_nmairpk1.h"
#include "native/gm_native_surface.h"
#include "rdna4_emu_types.h"

#include "amd/common/ac_gpu_info.h"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

/* Compile-time proof that zero Vulkan / SPIR-V headers are pulled into native headers. */
#if defined(VULKAN_H_) || defined(VK_VERSION_1_0) || defined(SPV_VERSION)
#error "Pure-native IOSurface / NMAIRPK1 stack must not include Vulkan or SPIR-V headers"
#endif

namespace {

using namespace gm::native;

static int g_suites_passed = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            return 1;                                                                    \
        }                                                                                \
    } while (0)

static std::string make_temp_dir() {
    const char *base = std::getenv("TMPDIR");
    if (!base || !base[0])
        base = "/tmp";
    std::string tmpl = std::string(base) + "/garnet_nmairpk1_XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    char *res = ::mkdtemp(buf.data());
    return res ? std::string(res) : std::string();
}

static int failing_seatbelt_fsync(int /*fd*/) {
    errno = EPERM;
    return -1;
}

static bool deny_seatbelt_sandbox(const char * /*path*/, void *ctx) {
    auto *calls = static_cast<uint32_t *>(ctx);
    if (calls)
        (*calls)++;
    return false;
}

/* ---- Suite 1: All 6 RDNA 4 SKUs, DCN 4.01 DML Parity & Planar NV12/P010 ---- */

static int test_dcn_dml_parity_and_planar_all_skus() {
    CHECK(RDNA4_SKU_COUNT == 6);

    /* Verify exact 6-slot DCN 4.01 DML surface slot mapping and distinct bitmasks. */
    uint8_t seen_mask = 0u;
    const uint8_t bpps[2] = {4u, 8u};
    for (uint8_t bpp : bpps) {
        const uint32_t s_lin = dcn_dml_surface_slot(bpp, kAddr3Linear, false);
        const uint32_t s_til = dcn_dml_surface_slot(bpp, kAddr3_64KB_2D, false);
        const uint32_t s_dcc = dcn_dml_surface_slot(bpp, kAddr3_64KB_2D, true);
        CHECK(s_lin < kDcnDmlSlotCount && s_til < kDcnDmlSlotCount && s_dcc < kDcnDmlSlotCount);
        CHECK(dcn_dml_slot_bit(bpp, kAddr3Linear, false) == static_cast<uint8_t>(1u << s_lin));
        CHECK(dcn_dml_slot_bit(bpp, kAddr3_64KB_2D, false) == static_cast<uint8_t>(1u << s_til));
        CHECK(dcn_dml_slot_bit(bpp, kAddr3_64KB_2D, true) == static_cast<uint8_t>(1u << s_dcc));
        seen_mask |= dcn_dml_slot_bit(bpp, kAddr3Linear, false);
        seen_mask |= dcn_dml_slot_bit(bpp, kAddr3_64KB_2D, false);
        seen_mask |= dcn_dml_slot_bit(bpp, kAddr3_64KB_2D, true);
    }
    CHECK(seen_mask == 0x3Fu);

    /* Verify DCN HUBP/CNVC format resolution including 'RGhA' HUBP=24 + CNVC=25 + swap_rb. */
    const DcnPipeFormatSpec f_bgra = resolve_dcn_scanout_format(kIosFourccBGRA, 4u);
    CHECK(f_bgra.scanout_eligible && f_bgra.hubp_fmt == 8u && f_bgra.cnvc_fmt == 8u &&
          !f_bgra.swap_rb && !f_bgra.is_fp16);
    const DcnPipeFormatSpec f_rgba = resolve_dcn_scanout_format(kIosFourccRGBA, 4u);
    CHECK(f_rgba.scanout_eligible && f_rgba.hubp_fmt == 8u && f_rgba.cnvc_fmt == 8u &&
          f_rgba.swap_rb && !f_rgba.is_fp16);
    const DcnPipeFormatSpec f_l10r = resolve_dcn_scanout_format(kIosFourccL10R, 4u);
    CHECK(f_l10r.scanout_eligible && f_l10r.hubp_fmt == 10u && f_l10r.cnvc_fmt == 10u &&
          !f_l10r.swap_rb && !f_l10r.is_pq_encoded);
    const DcnPipeFormatSpec f_w30r = resolve_dcn_scanout_format(kIosFourccW30R, 4u);
    CHECK(!f_w30r.scanout_eligible && f_w30r.default_mtl_fmt == PixelFormat::BGR10_XR &&
          f_w30r.hubp_fmt == 0u && !f_w30r.is_pq_encoded);
    const DcnPipeFormatSpec f_w40a = resolve_dcn_scanout_format(kIosFourccW40A, 8u);
    CHECK(!f_w40a.scanout_eligible && f_w40a.default_mtl_fmt == PixelFormat::BGRA10_XR &&
          f_w40a.hubp_fmt == 0u && !f_w40a.is_pq_encoded);
    const DcnPipeFormatSpec f_ab30 = resolve_dcn_scanout_format(kIosFourccAB30, 4u);
    CHECK(f_ab30.scanout_eligible && f_ab30.hubp_fmt == 10u && f_ab30.swap_rb);
    const DcnPipeFormatSpec f_rgha = resolve_dcn_scanout_format(kIosFourccRGhA, 8u);
    CHECK(f_rgha.scanout_eligible && f_rgha.hubp_fmt == 24u && f_rgha.cnvc_fmt == 25u &&
          f_rgha.bpe == 8u && f_rgha.swap_rb && f_rgha.is_fp16);
    /* Wrong BPE on 'RGhA' fails closed. */
    CHECK(!resolve_dcn_scanout_format(kIosFourccRGhA, 4u).scanout_eligible);

    /* Run real Mesa ac_compute_surface / libaddrlib checks across all 6 RDNA 4 SKUs. */
    for (int i = 0; i < RDNA4_SKU_COUNT; ++i) {
        const rdna4_sku_profile_t *sku = rdna4_get_sku_profile(static_cast<rdna4_sku_id_t>(i));
        CHECK(sku != nullptr);

        NativeSurfaceContext ctx;
        std::string err;
        CHECK(ctx.init_for_gfx12_sku(sku->is_navi48, sku->num_se, sku->num_cu_total,
                                     sku->vram_total_bytes, sku->bar0_visible_bytes, err));

        struct FormatCase {
            uint32_t fourcc;
            PixelFormat mtl_fmt;
            uint32_t bpe;
            uint32_t width;
            uint32_t height;
            uint32_t exp_slot_dcc;
            uint32_t exp_slot_nodcc;
            uint32_t exp_slot_lin;
            uint32_t exp_swath_rows;
        };
        const FormatCase cases[] = {
            {kIosFourccBGRA, PixelFormat::BGRA8Unorm,   4u, 1920u, 1080u, 2u, 1u, 0u, 8u},
            {kIosFourccRGBA, PixelFormat::RGBA8Unorm,   4u, 2560u, 1440u, 2u, 1u, 0u, 8u},
            {kIosFourccL10R, PixelFormat::BGR10A2Unorm, 4u, 3840u, 2160u, 2u, 1u, 0u, 8u},
            {kIosFourccAB30, PixelFormat::RGB10A2Unorm, 4u, 3840u, 2160u, 2u, 1u, 0u, 8u},
            {kIosFourccRGhA, PixelFormat::RGBA16Float,  8u, 3840u, 2160u, 5u, 4u, 3u, 4u},
        };

        for (const auto &fc : cases) {
            /* (a) Zero-copy SW_64KB_2D + Inline DCC scanout. */
            IoSurfaceDesc d = {};
            d.iosurface_id = 100u + static_cast<uint32_t>(i);
            d.fourcc = fc.fourcc;
            d.mtl_format = fc.mtl_fmt;
            d.width = fc.width;
            d.height = fc.height;
            d.bytes_per_row = static_cast<uint32_t>(align_up_u64(fc.width * fc.bpe, 256u));
            d.bytes_per_elem = fc.bpe;
            d.mtl_usage = kMtlTexUsageShaderRead | kMtlTexUsageRenderTarget;
            d.is_scanout = true;
            d.allow_tiled = true;
            d.allow_dcc = true;

            IoSurfaceImportPlan plan = plan_iosurface_import(ctx, d);
            CHECK(plan.path == IoSurfaceBackingPath::IoAccelVram);
            CHECK(plan.reject_reason == IoSurfaceImportReject::None);
            CHECK(plan.dml.valid);
            CHECK(plan.dml.bpp == fc.bpe);
            CHECK(plan.dml.swizzle_mode == kAddr3_64KB_2D);
            CHECK(plan.dml.dcc_enabled);
            CHECK(plan.dml.dml_slot == fc.exp_slot_dcc);
            CHECK(plan.dml.dml_slot_bit == static_cast<uint8_t>(1u << fc.exp_slot_dcc));
            CHECK(plan.dml.swath_height_rows == fc.exp_swath_rows);
            CHECK(plan.dml.required_align >= kDcnTiled64kAlignBytes);
            CHECK(!plan.linear_fallback);
            CHECK((plan.kernel_import_flags & kIoAccelImportAllowTiled64k2d) != 0u);
            CHECK((plan.kernel_import_flags & kIoAccelImportAllowDcc64k2d) != 0u);
            CHECK(plan.kernel_writable && plan.gpu_pte_writable);

            /* Verify real GFX12 SQ_IMG_RSRC 8-DW descriptor generation on the planned layout. */
            uint32_t img_desc[8] = {};
            NativeTextureViewDesc vdesc = {};
            vdesc.view_type = TextureType::Tex2D;
            vdesc.view_format = fc.mtl_fmt;
            vdesc.allow_dcc = true;
            CHECK(ctx.build_image_descriptor(plan.surface_layout, 0x0000000100000000ull,
                                             vdesc, img_desc, err));
            CHECK((img_desc[0] | img_desc[1] | img_desc[2] | img_desc[3]) != 0u);

            /* Verify kernel status decoder admits matching SW_64KB_2D + DCC status. */
            const uint32_t ok_status =
                (static_cast<uint32_t>(kAddr3_64KB_2D) << kIoAccelStatusSwizzleShift) |
                kIoAccelStatusDccBit |
                (static_cast<uint32_t>(DccMaxBlock::Block256B) << kIoAccelStatusDccMaxBlkShift) |
                kIoAccelStatusPageonDoneBit;
            uint8_t dec_sw = 0u;
            bool dec_dcc = false;
            DccMaxBlock dec_blk = DccMaxBlock::Block64B;
            bool dec_pageon = false;
            CHECK(validate_kernel_ioaccel_import_status(
                ok_status, true, true, fc.width, fc.height, fc.bpe,
                plan.dml.pitch_bytes, plan.dml.min_bo_bytes,
                &dec_sw, &dec_dcc, &dec_blk, &dec_pageon));
            CHECK(dec_sw == kAddr3_64KB_2D && dec_dcc && dec_blk == DccMaxBlock::Block256B &&
                  dec_pageon);
            /* Unauthorized DCC return when caller disallowed DCC MUST fail closed. */
            CHECK(!validate_kernel_ioaccel_import_status(
                ok_status, true, false, fc.width, fc.height, fc.bpe,
                plan.dml.pitch_bytes, plan.dml.min_bo_bytes,
                nullptr, nullptr, nullptr, nullptr));

            /* (b) SW_64KB_2D without DCC when ShaderWrite / storage_write is requested. */
            IoSurfaceDesc d_sw = d;
            d_sw.mtl_usage = kMtlTexUsageShaderRead | kMtlTexUsageShaderWrite;
            IoSurfaceImportPlan p_nodcc = plan_iosurface_import(ctx, d_sw);
            CHECK(p_nodcc.path == IoSurfaceBackingPath::IoAccelVram);
            CHECK(p_nodcc.dml.swizzle_mode == kAddr3_64KB_2D);
            CHECK(!p_nodcc.dml.dcc_enabled);
            CHECK(p_nodcc.dml.dml_slot == fc.exp_slot_nodcc);
            CHECK((p_nodcc.kernel_import_flags & kIoAccelImportAllowDcc64k2d) == 0u);

            /* (c) Linear fallback when allow_tiled == false. */
            IoSurfaceDesc d_lin = d;
            d_lin.allow_tiled = false;
            d_lin.mtl_usage = kMtlTexUsageShaderRead;
            IoSurfaceImportPlan p_lin = plan_iosurface_import(ctx, d_lin);
            CHECK(p_lin.path == IoSurfaceBackingPath::IoAccelVram);
            CHECK(p_lin.linear_fallback);
            CHECK(p_lin.dml.swizzle_mode == kAddr3Linear);
            CHECK(!p_lin.dml.dcc_enabled);
            CHECK(p_lin.dml.dml_slot == fc.exp_slot_lin);
            CHECK(!p_lin.kernel_writable);
            /* GPU PTE stays writable for Metal blit uploads even on ShaderRead-only IOSurface! */
            CHECK(p_lin.gpu_pte_writable);
        }

        /* Unaligned stride (bytes_per_row % 16 != 0) fails closed to HostImport standin. */
        IoSurfaceDesc bad_stride = {};
        bad_stride.iosurface_id = 777u;
        bad_stride.fourcc = kIosFourccBGRA;
        bad_stride.mtl_format = PixelFormat::BGRA8Unorm;
        bad_stride.width = 101u;
        bad_stride.height = 64u;
        bad_stride.bytes_per_row = 101u * 4u; /* 404 bytes: not 16B aligned */
        bad_stride.bytes_per_elem = 4u;
        IoSurfaceImportPlan p_bad = plan_iosurface_import(ctx, bad_stride);
        CHECK(p_bad.path == IoSurfaceBackingPath::HostImport);
        CHECK(p_bad.reject_reason == IoSurfaceImportReject::UnalignedStride);

        /* Planar NV12 ('420v') & P010 ('x420') reject single-plane ioaccel_vram and build 2-plane layouts. */
        IoSurfaceDesc nv12_single = {};
        nv12_single.iosurface_id = 888u;
        nv12_single.fourcc = kIosFourccNV12_420v;
        nv12_single.width = 1920u;
        nv12_single.height = 1080u;
        nv12_single.bytes_per_row = 1920u;
        nv12_single.bytes_per_elem = 1u;
        nv12_single.plane_count = 2u;
        IoSurfaceImportPlan p_nv12_single = plan_iosurface_import(ctx, nv12_single);
        CHECK(p_nv12_single.path == IoSurfaceBackingPath::HostImport);
        CHECK(p_nv12_single.reject_reason == IoSurfaceImportReject::PlanarRequiresHost);

        const PlanarYcbcrDescriptor nv12 = plan_planar_ycbcr_iosurface(
            ctx, kIosFourccNV12_420v, 1920u, 1080u, 1920u, 1920u, 1920ull * 1080ull,
            1920ull * 1080ull + 1920ull * 540ull);
        CHECK(nv12.valid && nv12.bit_depth == 8u && !nv12.full_range);
        CHECK(nv12.planes[0].mtl_format == PixelFormat::R8Unorm &&
              nv12.planes[0].width == 1920u && nv12.planes[0].height == 1080u &&
              nv12.planes[0].bpe == 1u && nv12.planes[0].surface_layout.valid &&
              nv12.planes[0].surface_layout.is_linear);
        CHECK(nv12.planes[1].mtl_format == PixelFormat::RG8Unorm &&
              nv12.planes[1].width == 960u && nv12.planes[1].height == 540u &&
              nv12.planes[1].bpe == 2u && nv12.planes[1].byte_offset == 1920ull * 1080ull &&
              nv12.planes[1].surface_layout.valid && nv12.planes[1].surface_layout.is_linear);

        const PlanarYcbcrDescriptor p010 = plan_planar_ycbcr_iosurface(
            ctx, kIosFourccP010_xf20, 3840u, 2160u, 7680u, 7680u, 7680ull * 2160ull,
            7680ull * 2160ull + 7680ull * 1080ull);
        CHECK(p010.valid && p010.bit_depth == 10u && p010.full_range);
        CHECK(p010.planes[0].mtl_format == PixelFormat::R16Unorm &&
              p010.planes[0].width == 3840u && p010.planes[0].height == 2160u &&
              p010.planes[0].bpe == 2u && p010.planes[0].surface_layout.valid);
        CHECK(p010.planes[1].mtl_format == PixelFormat::RG16Unorm &&
              p010.planes[1].width == 1920u && p010.planes[1].height == 1080u &&
              p010.planes[1].bpe == 4u && p010.planes[1].surface_layout.valid);

        /* Odd 4:2:0 dimensions retain the last chroma pair and row, even with
         * different padded pitches and a gap between the two planes. */
        for (uint32_t format : {kIosFourccNV12_420f, kIosFourccP010_x420}) {
            const bool ten_bit = format == kIosFourccP010_x420;
            const uint32_t y_pitch = ten_bit ? 80u : 48u;
            const uint32_t uv_pitch = ten_bit ? 96u : 64u;
            const uint64_t y_end = y_pitch * 19u;
            const uint64_t uv_start = y_end + 16u;
            const uint64_t end = uv_start + uv_pitch * 10u;
            auto plan = [&](uint64_t offset, uint64_t size) {
                return plan_planar_ycbcr_iosurface(ctx, format, 37u, 19u, y_pitch,
                                                   uv_pitch, offset, size);
            };
            const auto odd = plan(uv_start, end);
            CHECK(odd.valid && odd.bit_depth == (ten_bit ? 10u : 8u));
            CHECK(odd.full_range == !ten_bit && odd.total_bytes == end);
            CHECK(odd.planes[0].plane_bytes == y_end);
            CHECK(odd.planes[1].width == 19u && odd.planes[1].height == 10u);
            CHECK(odd.planes[1].byte_offset == uv_start &&
                  odd.planes[1].plane_bytes == end - uv_start);
            CHECK(!plan(y_end - 4u, end).valid);
            CHECK(!plan(uv_start, end - 1u).valid);
            CHECK(!plan(uv_start - 1u, end).valid);
        }
    }

    ++g_suites_passed;
    return 0;
}

/* ---- Suite 2: Issue #21 Invariants, WindowServer Gates & GL Drawable Handoff ---- */

static int test_issue21_ws_gate_and_gl_bridge() {
    /* 2a. host_import + GM_SHARED_VRAM_GTT_ONLY staging placement policy. */
    {
        /* GTT_ONLY succeeds in GTT when healthy, and FAILS CLOSED on GTT OOM (never spills to WC BAR0). */
        const StagingPlacementDecision gtt_ok = choose_iosurface_staging_placement(
            BarClass::FullBar, SharedVramStagingMode::Auto, SharedVramStagingMode::GttOnly, false, false);
        CHECK(gtt_ok.admitted && gtt_ok.domain == MemDomain::Gtt && !gtt_ok.spilled_to_wc_vram);

        const StagingPlacementDecision gtt_oom_full = choose_iosurface_staging_placement(
            BarClass::FullBar, SharedVramStagingMode::ForceOn, SharedVramStagingMode::GttOnly, false, true);
        CHECK(!gtt_oom_full.admitted && !gtt_oom_full.spilled_to_wc_vram);

        const StagingPlacementDecision gtt_oom_ws = choose_iosurface_staging_placement(
            BarClass::FullBar, SharedVramStagingMode::GttPreferFallback,
            SharedVramStagingMode::GttOnly, true, true);
        CHECK(!gtt_oom_ws.admitted && !gtt_oom_ws.spilled_to_wc_vram);

        /* GttPreferFallback (WindowServer): steady-state GTT; spills to Full-BAR BAR0 ONLY on GTT OOM. */
        const StagingPlacementDecision ws_normal = choose_iosurface_staging_placement(
            BarClass::FullBar, SharedVramStagingMode::GttPreferFallback,
            SharedVramStagingMode::GttPreferFallback, true, false);
        CHECK(ws_normal.admitted && ws_normal.domain == MemDomain::Gtt && !ws_normal.spilled_to_wc_vram);

        const StagingPlacementDecision ws_spill = choose_iosurface_staging_placement(
            BarClass::FullBar, SharedVramStagingMode::GttPreferFallback,
            SharedVramStagingMode::GttPreferFallback, true, true);
        CHECK(ws_spill.admitted && ws_spill.domain == MemDomain::Vram &&
              ws_spill.spilled_to_wc_vram && ws_spill.requires_wc_sfence &&
              ws_spill.requires_movntdqa_readback);

        /* Small-BAR and ForceOff (GARNET_SHARED_VRAM=0) NEVER spill to BAR0 even on GTT OOM. */
        const StagingPlacementDecision small_spill = choose_iosurface_staging_placement(
            BarClass::SmallBar, SharedVramStagingMode::GttPreferFallback,
            SharedVramStagingMode::GttPreferFallback, true, true);
        CHECK(!small_spill.admitted);

        const StagingPlacementDecision off_spill = choose_iosurface_staging_placement(
            BarClass::FullBar, SharedVramStagingMode::ForceOff,
            SharedVramStagingMode::GttPreferFallback, true, true);
        CHECK(!off_spill.admitted);
    }

    /* 2b. MOVNTDQA WC streaming readback fidelity across unaligned offsets & padded strides. */
    {
        std::vector<uint8_t> src(4096u, 0u);
        std::vector<uint8_t> dst(4096u, 0xEEu);
        for (size_t i = 0u; i < src.size(); ++i)
            src[i] = static_cast<uint8_t>((i * 37u + 13u) & 0xFFu);

        const size_t widths[] = {1u, 7u, 15u, 16u, 17u, 63u, 64u, 65u, 128u, 300u};
        for (size_t off = 0u; off < 16u; ++off) {
            for (size_t w : widths) {
                const size_t pitch = w + 19u;
                const size_t rows = 5u;
                std::fill(dst.begin(), dst.end(), 0xAAu);
                copy_rows_wc_streaming(dst.data() + off, src.data() + off, w, pitch, rows);
                for (size_t r = 0u; r < rows; ++r) {
                    const size_t row_base = off + r * pitch;
                    CHECK(std::memcmp(dst.data() + row_base, src.data() + row_base, w) == 0);
                    /* Padding bytes between rows must remain untouched. */
                    for (size_t p = w; p < pitch; ++p)
                        CHECK(dst[row_base + p] == 0xAAu);
                }
            }
        }
        /* Tight contiguous pitch == width_bytes path. */
        std::fill(dst.begin(), dst.end(), 0x55u);
        copy_rows_wc_streaming(dst.data() + 3u, src.data() + 3u, 257u, 257u, 4u);
        CHECK(std::memcmp(dst.data() + 3u, src.data() + 3u, 257u * 4u) == 0);
        CHECK(dst[2u] == 0x55u && dst[3u + 257u * 4u] == 0x55u);
    }

    /* 2c. Strict ioaccel_vram cross-usage UNSUPPORTED negative-cache isolation. */
    {
        NativeIoAccelNegCache nc;
        const uint32_t sid = 4242u;
        const uint32_t key_normal =
            ioaccel_neg_usage_key(kMtlTexUsageShaderRead | kMtlTexUsageRenderTarget, false, true);
        const uint32_t key_pfv =
            ioaccel_neg_usage_key(kMtlTexUsageShaderRead | kMtlTexUsagePixelFormatView, false, true);
        const uint32_t key_sw =
            ioaccel_neg_usage_key(kMtlTexUsageShaderRead | kMtlTexUsageShaderWrite, true, false);
        const uint32_t key_nodcc =
            ioaccel_neg_usage_key(kMtlTexUsageShaderRead | kMtlTexUsageRenderTarget, false, false);

        CHECK(key_normal != key_pfv && key_normal != key_sw && key_normal != key_nodcc);

        /* Reject PixelFormatView & ShaderWrite usages: MUST NOT poison normal scanout! */
        const uint64_t t0 = 1000000000ull;
        nc.record(sid, 1920u, 1080u, 7680u, key_pfv, kIoAccelNegUnsupportedTtlNs, t0);
        nc.record(sid, 1920u, 1080u, 7680u, key_sw, kIoAccelNegUnsupportedTtlNs, t0);

        CHECK(nc.contains(sid, 1920u, 1080u, 7680u, key_pfv, t0 + 1000ull));
        CHECK(nc.contains(sid, 1920u, 1080u, 7680u, key_sw, t0 + 1000ull));
        CHECK(!nc.contains(sid, 1920u, 1080u, 7680u, key_normal, t0 + 1000ull));
        CHECK(!nc.contains(sid, 1920u, 1080u, 7680u, key_nodcc, t0 + 1000ull));

        /* TTL expiry clears usage-specific rejections. */
        CHECK(!nc.contains(sid, 1920u, 1080u, 7680u, key_pfv, t0 + kIoAccelNegUnsupportedTtlNs));

        /* Recycled iosurface_id with changed geometry automatically purges stale records. */
        nc.record(sid, 1920u, 1080u, 7680u, key_pfv, kIoAccelNegUnsupportedTtlNs, t0);
        CHECK(!nc.contains(sid, 2560u, 1440u, 10240u, key_pfv, t0 + 1000ull));
        CHECK(!nc.contains(sid, 1920u, 1080u, 7680u, key_pfv, t0 + 2000ull));

        /* Surface-wide rejection (usage_key == 0) blocks all usages on that geometry. */
        nc.record(sid, 1920u, 1080u, 7680u, 0u, kIoAccelNegTransientTtlNs, t0);
        CHECK(nc.contains(sid, 1920u, 1080u, 7680u, key_normal, t0 + 1000ull));
        CHECK(nc.contains(sid, 1920u, 1080u, 7680u, key_pfv, t0 + 1000ull));
    }

    /* 2d. WindowServer commitAndHold deferral, fail-closed gates & bounded 1 ms flush. */
    {
        CommitAndHoldInput clean = {};
        CHECK(commit_and_hold_can_defer(clean));

        CommitAndHoldInput no_env = clean;
        no_env.env_hold_allowed = false;
        CHECK(!commit_and_hold_can_defer(no_env));

        CommitAndHoldInput has_ios = clean;
        has_ios.has_ios_writes = true;
        CHECK(!commit_and_hold_can_defer(has_ios));

        CommitAndHoldInput has_present = clean;
        has_present.has_present_drawables = true;
        CHECK(!commit_and_hold_can_defer(has_present));

        CommitAndHoldInput has_wait = clean;
        has_wait.has_pending_waits = true;
        CHECK(!commit_and_hold_can_defer(has_wait));

        CommitAndHoldInput has_cb = clean;
        has_cb.has_completed_handlers = true;
        CHECK(!commit_and_hold_can_defer(has_cb));

        CommitAndHoldInput is_m4 = clean;
        is_m4.is_metal4 = true;
        CHECK(!commit_and_hold_can_defer(is_m4));

        CommitAndHoldBatcher batcher(kHeldCbFlushTimeoutNs);
        CHECK(batcher.try_hold(101u, clean, 1000000ull));
        CHECK(batcher.try_hold(102u, clean, 1200000ull));
        CHECK(!batcher.try_hold(103u, has_ios, 1300000ull));
        CHECK(batcher.held_count() == 2u);
        CHECK(batcher.is_held(101u) && commit_and_hold_should_flush_on_query(batcher.is_held(101u)));
        CHECK(!batcher.timer_expired(1999999ull));
        CHECK(batcher.timer_expired(2000000ull));
        std::vector<uint64_t> flushed = batcher.flush_if_expired(2000000ull);
        CHECK(flushed.size() == 2u && flushed[0] == 101u && flushed[1] == 102u);
        CHECK(batcher.held_count() == 0u && batcher.total_flushes() == 1u);

        /* Non-deferrable commit preserves FIFO order via flush_all; query & empty flush are clean. */
        CHECK(batcher.try_hold(201u, clean, 3000000ull));
        CHECK(batcher.try_hold(202u, clean, 3100000ull));
        CHECK(commit_and_hold_should_flush_on_query(batcher.is_held(202u)));
        CHECK(!commit_and_hold_should_flush_on_query(batcher.is_held(999u)));
        std::vector<uint64_t> qflushed = batcher.flush_all();
        CHECK(qflushed.size() == 2u && qflushed[0] == 201u && qflushed[1] == 202u);
        CHECK(batcher.held_count() == 0u && batcher.total_flushes() == 2u);
        CHECK(batcher.flush_all().empty() && batcher.total_flushes() == 2u);
        CHECK(!batcher.is_held(201u) && !batcher.is_held(202u));
    }

    /* 2d-b. MEM-002 host_import gates/validation & IOS-001 read_only/pageon_done GL2 inv. */
    {
        CHECK(native_host_import_enabled(nullptr));
        CHECK(native_host_import_enabled(""));
        CHECK(!native_host_import_enabled("0"));
        CHECK(native_host_import_enabled("1"));
        CHECK(native_host_import_ready(true, nullptr));
        CHECK(!native_host_import_ready(true, "0"));
        CHECK(native_host_import_ready(false, nullptr));
        CHECK(!native_host_import_ready(false, "0"));
        CHECK(native_host_import_ready(false, "1"));

        std::string herr;
        void *aligned_ptr = reinterpret_cast<void *>(static_cast<uintptr_t>(0x100000ull));
        void *unaligned_ptr = reinterpret_cast<void *>(static_cast<uintptr_t>(0x100004ull));
        CHECK(validate_host_import_params(aligned_ptr, 8192ull, kPageBytes, herr));
        CHECK(!validate_host_import_params(nullptr, 4096ull, kPageBytes, herr));
        CHECK(!validate_host_import_params(aligned_ptr, 0ull, kPageBytes, herr));
        CHECK(!validate_host_import_params(unaligned_ptr, 4096ull, kPageBytes, herr));
        CHECK(!validate_host_import_params(aligned_ptr, 4097ull, kPageBytes, herr));

        const uint64_t ro_host = compute_host_import_vm_flags(kVmFlagWriteable | kVmFlagMtypeNc, true);
        CHECK((ro_host & kVmFlagReadable) != 0ull && (ro_host & kVmFlagWriteable) == 0ull);
        const uint64_t rw_host = compute_host_import_vm_flags(kVmFlagMtypeNc, false);
        CHECK((rw_host & kVmFlagReadable) != 0ull && (rw_host & kVmFlagWriteable) != 0ull);
        bool ro_out = false;
        CHECK(classify_host_vm_prot(false, false, ro_out, herr) && !ro_out);
        CHECK(classify_host_vm_prot(false, true, ro_out, herr) && ro_out);
        CHECK(!classify_host_vm_prot(true, false, ro_out, herr));
        CHECK(!classify_host_vm_prot(true, true, ro_out, herr));

        const uint64_t ro_ios = compute_ioaccel_import_vm_flags(kVmFlagWriteable | kVmFlagMtypeNc, true);
        CHECK((ro_ios & kVmFlagReadable) != 0ull && (ro_ios & kVmFlagWriteable) == 0ull);
        const uint64_t rw_ios = compute_ioaccel_import_vm_flags(kVmFlagMtypeNc, false);
        CHECK((rw_ios & kVmFlagReadable) != 0ull && (rw_ios & kVmFlagWriteable) != 0ull);

        CHECK(ioaccel_import_needs_gl2_inv(true));
        CHECK(!ioaccel_import_needs_gl2_inv(false));

        /* SW_64KB_2D decode + pageon_done propagation + mismatch fail-closed. */
        uint32_t exp_pitch = 0u, exp_h = 0u;
        uint64_t exp_bytes = 0ull;
        CHECK(gfx12_64k_2d_layout(256u, 256u, 4u, &exp_pitch, &exp_h, &exp_bytes));
        const uint32_t raw_sw_pageon =
            (kAddr3_64KB_2D << kIoAccelStatusSwizzleShift) | kIoAccelStatusPageonDoneBit;
        uint8_t out_sw = 0u;
        bool out_dcc = false, out_pageon = false;
        DccMaxBlock out_blk = DccMaxBlock::Block256B;
        CHECK(validate_kernel_ioaccel_import_status(raw_sw_pageon, true, false,
                                                    256u, 256u, 4u, exp_pitch, exp_bytes,
                                                    &out_sw, &out_dcc, &out_blk, &out_pageon));
        CHECK(out_sw == kAddr3_64KB_2D && !out_dcc && ioaccel_import_needs_gl2_inv(out_pageon));
        /* Disallowed tiled caller or wrong pitch must fail closed. */
        CHECK(!validate_kernel_ioaccel_import_status(raw_sw_pageon, false, false,
                                                     256u, 256u, 4u, exp_pitch, exp_bytes,
                                                     &out_sw, &out_dcc, &out_blk, &out_pageon));
        CHECK(!validate_kernel_ioaccel_import_status(raw_sw_pageon, true, false,
                                                     256u, 256u, 4u, exp_pitch + 256u, exp_bytes,
                                                     &out_sw, &out_dcc, &out_blk, &out_pageon));
    }

    /* 2e. GARNET_AIR_ACO_WS independent fail-closed WindowServer opt-in gate. */
    {
        /* Default OFF even when app-level GARNET_AIR_ACO=1 is set! */
        const WsNativeGateStatus def_ws =
            evaluate_ws_native_gate(true, nullptr, "1", false, false);
        CHECK(!def_ws.allowed && def_ws.decision == WsNativeGateDecision::DeniedDefaultOff);
        CHECK(std::strcmp(def_ws.release_status, "UNTESTED / RELEASE-BLOCKING") == 0);

        /* Non-"1" values stay strictly fail-closed OFF. */
        const char *bad_vals[] = {"", "0", "true", "yes", "on", "2", "10"};
        for (const char *v : bad_vals) {
            const WsNativeGateStatus st = evaluate_ws_native_gate(true, v, "1", false, false);
            CHECK(!st.allowed && st.decision == WsNativeGateDecision::DeniedDefaultOff);
        }

        /* Explicit GARNET_AIR_ACO_WS=1 opts in when neither safe_mode nor device_lost is latched. */
        const WsNativeGateStatus opt_in =
            evaluate_ws_native_gate(true, "1", "0", false, false);
        CHECK(opt_in.allowed && opt_in.decision == WsNativeGateDecision::AllowedOptIn);

        /* Safe mode and device-lost override GARNET_AIR_ACO_WS=1 fail-closed. */
        const WsNativeGateStatus sm = evaluate_ws_native_gate(true, "1", "1", true, false);
        CHECK(!sm.allowed && sm.decision == WsNativeGateDecision::DeniedSafeMode);
        const WsNativeGateStatus dl = evaluate_ws_native_gate(true, "1", "1", false, true);
        CHECK(!dl.allowed && dl.decision == WsNativeGateDecision::DeniedDeviceLost);

        /* Non-WindowServer process is not governed by GARNET_AIR_ACO_WS. */
        const WsNativeGateStatus app = evaluate_ws_native_gate(false, "1", "1", false, false);
        CHECK(!app.allowed && app.decision == WsNativeGateDecision::NotWindowServer);
    }

    /* 2f. Pure-native GarnetGLDrawableHandoff & GlirBridgeHandoffDesc. */
    {
        NativeSurfaceContext ctx;
        std::string err;
        CHECK(ctx.init_for_gfx12_sku(false, 2u, 32u, 16ull << 30, 16ull << 30, err));

        const uint32_t sids[2] = {501u, 502u};
        const uint32_t ports[2] = {0x1101u, 0x1102u};
        const uint64_t vas[2] = {0x0000000200000000ull, 0x0000000204000000ull};

        GarnetGLDrawableHandoff gl_bgra;
        CHECK(build_gl_drawable_handoff(ctx, 7u, 1920u, 1080u, 0u, sids, ports, vas, gl_bgra, err));
        CHECK(gl_bgra.valid && gl_bgra.connect_handle == (kGlDrawableConnectTag | 7ull));
        CHECK(gl_bgra.fourcc == kIosFourccBGRA && gl_bgra.bpp == 4u);
        CHECK(gl_bgra.buffers[0].valid && gl_bgra.buffers[1].valid);
        CHECK(gl_bgra.buffers[0].surface_layout.valid &&
              gl_bgra.buffers[0].surface_layout.swizzle_mode == kAddr3_64KB_2D);

        GarnetGLDrawableHandoff gl_hdr;
        CHECK(build_gl_drawable_handoff(ctx, 8u, 2560u, 1440u, 0xBu, sids, ports, vas, gl_hdr, err));
        CHECK(gl_hdr.valid && gl_hdr.fourcc == kIosFourccRGhA && gl_hdr.bpp == 8u &&
              gl_hdr.mtl_format == PixelFormat::RGBA16Float);

        /* Validate lowered GLCoreIR -> LLVM AIR handoff attached to GarnetGLDrawableHandoff. */
        const uint8_t air_bc[8] = {0x42u, 0x43u, 0xC0u, 0xDEu, 0x01u, 0x02u, 0x03u, 0x04u};
        GlirBridgeHandoffDesc glir = {};
        glir.bitcode_kind = GlirBitcodeKind::GlCoreIr;
        glir.llvm_version = 32023u;
        glir.air_bitcode = air_bc;
        glir.air_bitcode_size = sizeof(air_bc);
        glir.bridge_lowered = true;
        glir.rasterization_enabled = true; /* Depth-only passes keep rasterization enabled */
        glir.drawable = &gl_bgra;
        CHECK(validate_glir_bridge_handoff(glir, err));

        /* Unlowered GLCoreIR fails closed. */
        GlirBridgeHandoffDesc unlowered = glir;
        unlowered.bridge_lowered = false;
        CHECK(!validate_glir_bridge_handoff(unlowered, err));

        /* Non-AIR magic fails closed. */
        const uint8_t bogus_bc[8] = {0x00u, 0x01u, 0x02u, 0x03u, 0x04u, 0x05u, 0x06u, 0x07u};
        GlirBridgeHandoffDesc bad_magic = glir;
        bad_magic.air_bitcode = bogus_bc;
        CHECK(!validate_glir_bridge_handoff(bad_magic, err));
    }

    ++g_suites_passed;
    return 0;
}

/* ---- Suite 3: NMAIRPK1 Deterministic Pack, Atomic Replace & Seatbelt Fallback ---- */

static int test_nmairpk1_pack_and_seatbelt_fallback() {
    const std::string tmp_dir = make_temp_dir();
    CHECK(!tmp_dir.empty());

    const Sha256Digest metallib_sha = Sha256::hash_bytes("synthetic-system-metallib-v1", 28u);
    const Sha256Digest cinfo_sha = Sha256::hash_bytes("gfx12-compiler-info", 19u);
    const Sha256Digest abi_sha =
        compute_nmairpk1_compiler_abi_hash(cinfo_sha, "6f710eefeb64", 0x32abd78b0c61c415ull, 1u);

    Nmairpk1Identity id = {};
    id.source_metallib_sha256 = metallib_sha;
    id.macos_build = "26A100";
    id.compiler_abi_sha256 = abi_sha;
    id.gfx_level = 12u;
    id.garnet_abi_version = 1u;

    Nmairpk1FunctionRecord f_vert = {};
    f_vert.function_name = "ws_composite_vs";
    f_vert.variant_key_sha256 = Sha256::hash_bytes("vs-default", 10u);
    f_vert.stage = Nmairpk1Stage::Vertex;
    f_vert.shader_config.num_sgprs = 24u;
    f_vert.shader_config.num_vgprs = 16u;
    f_vert.shader_config.wave_size = 64u;
    f_vert.isa_bytes = {0x00u, 0x00u, 0x81u, 0xBFu, 0x00u, 0x00u, 0x9Fu, 0xBFu};
    f_vert.meta_bytes = {0x11u, 0x22u, 0x33u, 0x44u};

    Nmairpk1FunctionRecord f_frag = {};
    f_frag.function_name = "ws_composite_fs";
    f_frag.variant_key_sha256 = Sha256::hash_bytes("fs-bgra8", 8u);
    f_frag.stage = Nmairpk1Stage::Fragment;
    f_frag.shader_config.num_sgprs = 32u;
    f_frag.shader_config.num_vgprs = 28u;
    f_frag.shader_config.wave_size = 32u;
    f_frag.isa_bytes = {0x00u, 0x00u, 0x80u, 0xBFu, 0x00u, 0x00u, 0x81u, 0xBFu,
                        0x00u, 0x00u, 0x9Fu, 0xBFu, 0x00u, 0x00u, 0x9Fu, 0xBFu};
    f_frag.meta_bytes = {0xAAu, 0xBBu};

    /* 3a. Deterministic serialization regardless of insertion order + duplicate rejection. */
    Nmairpk1Builder b1;
    b1.set_identity(id);
    CHECK(b1.add_function(f_vert) == Nmairpk1Status::Ok);
    CHECK(b1.add_function(f_frag) == Nmairpk1Status::Ok);
    CHECK(b1.add_function(f_frag) == Nmairpk1Status::DuplicateEntry);

    Nmairpk1Builder b2;
    b2.set_identity(id);
    CHECK(b2.add_function(f_frag) == Nmairpk1Status::Ok);
    CHECK(b2.add_function(f_vert) == Nmairpk1Status::Ok);

    std::vector<uint8_t> bytes1, bytes2;
    Sha256Digest sha1 = {}, sha2 = {};
    std::string err;
    CHECK(b1.serialize(bytes1, &sha1, &err) == Nmairpk1Status::Ok);
    CHECK(b2.serialize(bytes2, &sha2, &err) == Nmairpk1Status::Ok);
    CHECK(bytes1 == bytes2);
    CHECK(sha1 == sha2);

    /* 3b. Atomic write via O_CREAT|O_EXCL|O_NOFOLLOW + 0644 + rename() + Seatbelt fsync tolerance. */
    const std::string pack_path = tmp_dir + "/system_shaders.nmairpk1";
    b1.set_fsync_hook(failing_seatbelt_fsync);
    Sha256Digest disk_sha = {};
    CHECK(b1.write_atomic_pack(pack_path, &disk_sha, &err) == Nmairpk1Status::Ok);
    CHECK(disk_sha == sha1);

    struct stat st1 = {};
    CHECK(::stat(pack_path.c_str(), &st1) == 0);
    CHECK((st1.st_mode & 0777u) == 0644u);

    /* Non-root file MUST fail closed when require_root_owned=true (if running unprivileged). */
    if (::geteuid() != 0) {
        Nmairpk1ReadPolicy root_pol = {};
        root_pol.require_root_owned = true;
        Nmairpk1Reader root_reader;
        CHECK(root_reader.load_from_file(pack_path, root_pol, &err) ==
              Nmairpk1Status::BadOwnershipOrMode);
        CHECK(!root_reader.is_loaded());
    }

    /* Valid read-only load with identity verification. */
    Nmairpk1ReadPolicy test_pol = {};
    test_pol.require_root_owned = false;
    test_pol.forbid_group_or_world_writable = true;
    test_pol.verify_identity = true;
    test_pol.expected_identity = id;

    Nmairpk1Reader reader_v1;
    CHECK(reader_v1.load_from_file(pack_path, test_pol, &err) == Nmairpk1Status::Ok);
    CHECK(reader_v1.is_loaded() && reader_v1.entry_count() == 2u);
    CHECK(reader_v1.header().macos_build == "26A100");
    const uint64_t inode_v1 = reader_v1.loaded_inode();

    Nmairpk1FunctionRecord out_rec;
    CHECK(reader_v1.find("ws_composite_vs", f_vert.variant_key_sha256, out_rec));
    CHECK(out_rec.isa_bytes == f_vert.isa_bytes && out_rec.meta_bytes == f_vert.meta_bytes &&
          out_rec.shader_config.num_sgprs == 24u);
    CHECK(reader_v1.find("ws_composite_fs", f_frag.variant_key_sha256, out_rec));
    CHECK(out_rec.isa_bytes == f_frag.isa_bytes && out_rec.shader_config.wave_size == 32u);
    CHECK(!reader_v1.find("nonexistent", f_vert.variant_key_sha256, out_rec));

    /* 3c. Atomic inode replacement while reader_v1 remains active (zero SIGBUS). */
    Nmairpk1Builder b_v2;
    Nmairpk1Identity id_v2 = id;
    id_v2.macos_build = "26A200";
    b_v2.set_identity(id_v2);
    CHECK(b_v2.add_function(f_vert) == Nmairpk1Status::Ok);
    Nmairpk1FunctionRecord f_hdr = f_frag;
    f_hdr.function_name = "ws_hdr10_tone_fs";
    CHECK(b_v2.add_function(f_hdr) == Nmairpk1Status::Ok);
    CHECK(b_v2.write_atomic_pack(pack_path, nullptr, &err) == Nmairpk1Status::Ok);

    /* Old reader still serves v1 safely in memory; new reader picks up new inode & v2 entries. */
    CHECK(reader_v1.find("ws_composite_fs", f_frag.variant_key_sha256, out_rec));
    Nmairpk1ReadPolicy pol_v2 = test_pol;
    pol_v2.expected_identity = id_v2;
    Nmairpk1Reader reader_v2;
    CHECK(reader_v2.load_from_file(pack_path, pol_v2, &err) == Nmairpk1Status::Ok);
    CHECK(reader_v2.loaded_inode() != inode_v1);
    CHECK(reader_v2.find("ws_hdr10_tone_fs", f_hdr.variant_key_sha256, out_rec));

    /* Stale macOS build / compiler ABI identity MUST fail closed with IdentityMismatch. */
    Nmairpk1Reader stale_reader;
    CHECK(stale_reader.load_from_file(pack_path, test_pol, &err) ==
          Nmairpk1Status::IdentityMismatch);

    /* 3d. Corrupt header, wrong version, truncated buffer, bad SHA-256 hash. */
    {
        Nmairpk1ReadPolicy mem_pol = {};
        mem_pol.require_root_owned = false;

        std::vector<uint8_t> bad_magic = bytes1;
        bad_magic[0] = 'X';
        Nmairpk1Reader r;
        CHECK(r.load_from_bytes(bad_magic.data(), bad_magic.size(), mem_pol) ==
              Nmairpk1Status::CorruptHeader);

        std::vector<uint8_t> bad_ver = bytes1;
        bad_ver[8] = 99u;
        CHECK(r.load_from_bytes(bad_ver.data(), bad_ver.size(), mem_pol) ==
              Nmairpk1Status::UnsupportedVersion);

        CHECK(r.load_from_bytes(bytes1.data(), kNmairpk1HeaderBytes - 1u, mem_pol) ==
              Nmairpk1Status::TruncatedOrOverflow);
        CHECK(r.load_from_bytes(bytes1.data(), bytes1.size() - 4u, mem_pol) ==
              Nmairpk1Status::TruncatedOrOverflow);

        std::vector<uint8_t> flipped_isa = bytes1;
        flipped_isa.back() ^= 0x01u;
        CHECK(r.load_from_bytes(flipped_isa.data(), flipped_isa.size(), mem_pol) ==
              Nmairpk1Status::CorruptHash);

        std::vector<uint8_t> flipped_hash = bytes1;
        flipped_hash[224] ^= 0x80u;
        CHECK(r.load_from_bytes(flipped_hash.data(), flipped_hash.size(), mem_pol) ==
              Nmairpk1Status::CorruptHash);
    }

    /* 3e. Symlink refusal (O_NOFOLLOW) and group/world-writable mode refusal. */
    {
        const std::string sym_path = tmp_dir + "/symlink.nmairpk1";
        CHECK(::symlink(pack_path.c_str(), sym_path.c_str()) == 0);
        Nmairpk1Reader sym_reader;
        CHECK(sym_reader.load_from_file(sym_path, pol_v2) == Nmairpk1Status::SymlinkRefused);
        CHECK(b_v2.write_atomic_pack(sym_path) == Nmairpk1Status::SymlinkRefused);
        ::unlink(sym_path.c_str());

        CHECK(::chmod(pack_path.c_str(), 0664) == 0);
        Nmairpk1Reader writable_reader;
        CHECK(writable_reader.load_from_file(pack_path, pol_v2) ==
              Nmairpk1Status::BadOwnershipOrMode);
        CHECK(::chmod(pack_path.c_str(), 0644) == 0);
    }

    /* 3f. Seatbelt-unreadable fallback (WindowServer / WebKit.GPU / sandboxed App). */
    {
        /* Simulate Seatbelt denial via sandbox hook. */
        uint32_t sandbox_checks = 0u;
        Nmairpk1ReadPolicy sb_pol = pol_v2;
        sb_pol.sandbox_path_readable_fn = deny_seatbelt_sandbox;
        sb_pol.sandbox_ctx = &sandbox_checks;

        Nmairpk1CacheWithFallback cache(64u * 1024u);
        CHECK(cache.init_from_file(pack_path, sb_pol, &err) == Nmairpk1Status::SandboxDenied);
        CHECK(sandbox_checks == 1u);
        CHECK(cache.using_memory_fallback());

        /* Cache misses gracefully, accepts in-memory fallback compilation, and serves hits. */
        Nmairpk1FunctionRecord rec;
        CHECK(!cache.lookup("ws_composite_vs", f_vert.variant_key_sha256, rec));
        CHECK(cache.insert_memory_fallback(f_vert));
        CHECK(cache.lookup("ws_composite_vs", f_vert.variant_key_sha256, rec));
        CHECK(rec.isa_bytes == f_vert.isa_bytes);
        const Nmairpk1FallbackStats st = cache.stats();
        CHECK(!st.pack_loaded && st.pack_status == Nmairpk1Status::SandboxDenied &&
              st.fallback_mem_hits == 1u && st.fallback_mem_inserts == 1u);

        /* Also test OS-level EACCES (chmod 0000) fallback when running unprivileged. */
        if (::geteuid() != 0) {
            CHECK(::chmod(pack_path.c_str(), 0000) == 0);
            Nmairpk1CacheWithFallback eacces_cache(64u * 1024u);
            CHECK(eacces_cache.init_from_file(pack_path, pol_v2, &err) ==
                  Nmairpk1Status::SandboxDenied);
            CHECK(eacces_cache.using_memory_fallback());
            CHECK(eacces_cache.insert_memory_fallback(f_frag));
            CHECK(eacces_cache.lookup("ws_composite_fs", f_frag.variant_key_sha256, rec));
            CHECK(::chmod(pack_path.c_str(), 0644) == 0);
        }

        /* When readable and verified, pack serves directly with pack_hits > 0. */
        Nmairpk1CacheWithFallback live_cache(64u * 1024u);
        CHECK(live_cache.init_from_file(pack_path, pol_v2, &err) == Nmairpk1Status::Ok);
        CHECK(!live_cache.using_memory_fallback());
        CHECK(live_cache.lookup("ws_hdr10_tone_fs", f_hdr.variant_key_sha256, rec));
        CHECK(live_cache.stats().pack_hits == 1u);
    }

    ::unlink(pack_path.c_str());
    ::rmdir(tmp_dir.c_str());

    ++g_suites_passed;
    return 0;
}

static int test_ioaccel_vram_zerocopy_state_machine_and_caches() {
    /* 1. Default-ON gate matrix with =0 kill-switch (including WindowServer). */
    CHECK(native_iosurface_zerocopy_ready(false, nullptr));
    CHECK(native_iosurface_zerocopy_ready(false, ""));
    CHECK(!native_iosurface_zerocopy_ready(false, "0"));
    CHECK(native_iosurface_zerocopy_ready(false, "1"));
    CHECK(native_iosurface_zerocopy_ready(true, nullptr));
    CHECK(!native_iosurface_zerocopy_ready(true, "0"));
    CHECK(native_iosurface_zerocopy_ready(true, "1"));

    /* 2. Displayable FourCC whitelist (RGBA/AB30 match DCN scanout; XR10 'w30r'/'w40a' excluded). */
    const uint32_t allowed4[7] = {
        kIosFourccARGB, kIosFourccXRGB, kIosFourccBGRA,
        kIosFourccBGRX, kIosFourccRGBA, kIosFourccL10R,
        kIosFourccAB30,
    };
    for (uint32_t fcc : allowed4) {
        CHECK(is_displayable_scanout_fourcc(fcc, 4u));
        CHECK(!is_displayable_scanout_fourcc(fcc, 8u));
        CHECK(resolve_dcn_scanout_format(fcc, 4u).scanout_eligible);
    }
    CHECK(!is_displayable_scanout_fourcc(kIosFourccW30R, 4u));
    CHECK(!is_displayable_scanout_fourcc(kIosFourccW40A, 8u));
    CHECK(is_displayable_scanout_fourcc(kIosFourccRGhA, 8u));
    CHECK(!is_displayable_scanout_fourcc(kIosFourccRGhA, 4u));
    CHECK(!is_displayable_scanout_fourcc(kIosFourccNV12_420v, 1u));
    CHECK(!is_displayable_scanout_fourcc(0x52382020u /* 'R8  ' */, 1u));

    /* 3. protectionOptions rejection, scanout whitelist routing, plane_count > 1, F_WRITABLE vs PTE. */
    const rdna4_sku_profile_t *sku = rdna4_get_sku_profile(static_cast<rdna4_sku_id_t>(0));
    CHECK(sku != nullptr);
    NativeSurfaceContext ctx;
    std::string err;
    CHECK(ctx.init_for_gfx12_sku(sku->is_navi48, sku->num_se, sku->num_cu_total,
                                 sku->vram_total_bytes, sku->bar0_visible_bytes, err));

    IoSurfaceDesc prot{};
    prot.iosurface_id = 500u;
    prot.fourcc = kIosFourccBGRA;
    prot.mtl_format = PixelFormat::BGRA8Unorm;
    prot.width = 256u;
    prot.height = 256u;
    prot.bytes_per_row = 1024u;
    prot.bytes_per_elem = 4u;
    prot.protection_options = 1u;
    prot.is_windowserver = false;
    const IoSurfaceImportPlan p_prot = plan_iosurface_import(ctx, prot);
    CHECK(p_prot.path == IoSurfaceBackingPath::Rejected &&
          p_prot.reject_reason == IoSurfaceImportReject::ProtectedSurface);

    /* Protected WindowServer IOSurface routes to GPU-VM-only path (zero CPU VA). */
    IoSurfaceDesc prot_ws = prot;
    prot_ws.is_windowserver = true;
    const IoSurfaceImportPlan p_prot_ws = plan_iosurface_import(ctx, prot_ws);
    CHECK(p_prot_ws.path == IoSurfaceBackingPath::ProtectedGpuOnly &&
          p_prot_ws.reject_reason == IoSurfaceImportReject::None &&
          !p_prot_ws.kernel_writable && !p_prot_ws.gpu_pte_writable &&
          !p_prot_ws.dcc_compatible && p_prot_ws.surface_layout.valid &&
          p_prot_ws.surface_layout.is_linear);
    CHECK(!iosurface_host_import_allowed(
              IoSurfaceBackingPath::ProtectedGpuOnly, 4096ull * 1024ull, 1024u, 4u, 0x100000ull));

    /* Planar protected video (NV12 Y plane) in WindowServer also routes to ProtectedGpuOnly. */
    IoSurfaceDesc prot_ws_nv12{};
    prot_ws_nv12.iosurface_id = 501u;
    prot_ws_nv12.fourcc = kIosFourccNV12_420v;
    prot_ws_nv12.mtl_format = PixelFormat::R8Unorm;
    prot_ws_nv12.width = 1920u;
    prot_ws_nv12.height = 1080u;
    prot_ws_nv12.bytes_per_row = 2048u;
    prot_ws_nv12.bytes_per_elem = 1u;
    prot_ws_nv12.plane_count = 2u;
    prot_ws_nv12.plane_index = 0u;
    prot_ws_nv12.protection_options = 1u;
    prot_ws_nv12.is_windowserver = true;
    const IoSurfaceImportPlan p_prot_ws_nv12 = plan_iosurface_import(ctx, prot_ws_nv12);
    CHECK(p_prot_ws_nv12.path == IoSurfaceBackingPath::ProtectedGpuOnly &&
          p_prot_ws_nv12.reject_reason == IoSurfaceImportReject::None &&
          p_prot_ws_nv12.surface_layout.valid && p_prot_ws_nv12.surface_layout.is_linear);

    /* Protected WindowServer with missing surfaceID or non-256B pitch fails closed. */
    IoSurfaceDesc prot_ws_no_id = prot_ws;
    prot_ws_no_id.iosurface_id = 0u;
    const IoSurfaceImportPlan p_prot_ws_no_id = plan_iosurface_import(ctx, prot_ws_no_id);
    CHECK(p_prot_ws_no_id.path == IoSurfaceBackingPath::Rejected &&
          p_prot_ws_no_id.reject_reason == IoSurfaceImportReject::ProtectedSurface);
    IoSurfaceDesc prot_ws_unaligned = prot_ws;
    prot_ws_unaligned.bytes_per_row = 1040u;
    const IoSurfaceImportPlan p_prot_ws_unaligned = plan_iosurface_import(ctx, prot_ws_unaligned);
    CHECK(p_prot_ws_unaligned.path == IoSurfaceBackingPath::Rejected &&
          p_prot_ws_unaligned.reject_reason == IoSurfaceImportReject::UnalignedStride);

    IoSurfaceDesc non_displayable = prot;
    non_displayable.protection_options = 0u;
    non_displayable.fourcc = 0x52382020u; /* 'R8  ': not a displayable scanout FourCC */
    non_displayable.mtl_format = PixelFormat::BGRA8Unorm;
    non_displayable.enforce_displayable_fourcc = true;
    const IoSurfaceImportPlan p_non_wl = plan_iosurface_import(ctx, non_displayable);
    CHECK(p_non_wl.path == IoSurfaceBackingPath::HostImport &&
          p_non_wl.reject_reason == IoSurfaceImportReject::UnsupportedFormat);

    IoSurfaceDesc multi_plane = prot;
    multi_plane.protection_options = 0u;
    multi_plane.plane_count = 2u;
    const IoSurfaceImportPlan p_mp = plan_iosurface_import(ctx, multi_plane);
    CHECK(p_mp.path == IoSurfaceBackingPath::HostImport && !p_mp.dml.dcc_enabled);

    /* F_WRITABLE strictly Unknown|ShaderWrite|RenderTarget; GPU PTE always writable. */
    CHECK(ioaccel_import_kernel_writable(kMtlTexUsageUnknown));
    CHECK(!ioaccel_import_kernel_writable(kMtlTexUsageShaderRead));
    CHECK(ioaccel_import_kernel_writable(kMtlTexUsageShaderWrite));
    CHECK(ioaccel_import_kernel_writable(kMtlTexUsageRenderTarget));
    CHECK(ioaccel_import_gpu_pte_writable(kMtlTexUsageShaderRead));
    CHECK(ioaccel_import_gpu_pte_writable(kMtlTexUsageRenderTarget));

    IoSurfaceDesc ro_tex = prot;
    ro_tex.protection_options = 0u;
    ro_tex.mtl_usage = kMtlTexUsageShaderRead;
    ro_tex.prefer_dcc_128b = true;
    ro_tex.enforce_displayable_fourcc = true;
    const IoSurfaceImportPlan p_ro = plan_iosurface_import(ctx, ro_tex);
    CHECK(p_ro.path == IoSurfaceBackingPath::IoAccelVram &&
          !p_ro.kernel_writable && p_ro.gpu_pte_writable &&
          (p_ro.kernel_import_flags & kIoAccelImportWritable) == 0u &&
          (p_ro.kernel_import_flags & kIoAccelImportAllowTiled64k2d) != 0u &&
          (p_ro.kernel_import_flags & kIoAccelImportAllowDcc64k2d) != 0u &&
          (p_ro.kernel_import_flags & kIoAccelImportAllowDcc128B) != 0u);

    IoSurfaceDesc rt_tex = ro_tex;
    rt_tex.mtl_usage = kMtlTexUsageRenderTarget;
    const IoSurfaceImportPlan p_rt = plan_iosurface_import(ctx, rt_tex);
    CHECK(p_rt.path == IoSurfaceBackingPath::IoAccelVram &&
          p_rt.kernel_writable && p_rt.gpu_pte_writable &&
          (p_rt.kernel_import_flags & kIoAccelImportWritable) != 0u);

    /* 3a. PixelFormatView + has_srgb_partner keeps DCC enabled for BGRA8/RGBA8 scanout pairs. */
    CHECK(pixel_format_has_srgb_partner(PixelFormat::BGRA8Unorm) &&
          pixel_format_has_srgb_partner(PixelFormat::BGRA8Unorm_sRGB) &&
          pixel_format_has_srgb_partner(PixelFormat::RGBA8Unorm) &&
          pixel_format_has_srgb_partner(PixelFormat::RGBA8Unorm_sRGB) &&
          !pixel_format_has_srgb_partner(PixelFormat::RGBA16Float) &&
          !pixel_format_has_srgb_partner(PixelFormat::RGB10A2Unorm));
    CHECK(dcc_view_format_compatible(PixelFormat::BGRA8Unorm, PixelFormat::BGRA8Unorm_sRGB) &&
          dcc_view_format_compatible(PixelFormat::R8Unorm, PixelFormat::R8Unorm_sRGB) &&
          dcc_view_format_compatible(PixelFormat::RG8Unorm_sRGB, PixelFormat::RG8Unorm) &&
          dcc_view_format_compatible(PixelFormat::RGBA8Unorm_sRGB, PixelFormat::RGBA8Unorm) &&
          dcc_view_format_compatible(PixelFormat::RGBA16Float, PixelFormat::RGBA16Float) &&
          !dcc_view_format_compatible(PixelFormat::BGRA8Unorm, PixelFormat::R32Uint));
    IoSurfaceDesc pfv_tex = ro_tex;
    pfv_tex.mtl_usage = kMtlTexUsageShaderRead | kMtlTexUsagePixelFormatView;
    pfv_tex.has_srgb_partner = pixel_format_has_srgb_partner(pfv_tex.mtl_format);
    const IoSurfaceImportPlan p_pfv = plan_iosurface_import(ctx, pfv_tex);
    CHECK(p_pfv.path == IoSurfaceBackingPath::IoAccelVram && p_pfv.dcc_compatible &&
          (p_pfv.kernel_import_flags & kIoAccelImportAllowDcc64k2d) != 0u);
    CHECK(kIoAccelNegCacheCap == 256u);

    /* 4. Hit-1 admission cache (256 MiB app / 512 MiB WS caps + split can_admit/commit_admitted). */
    NativeIoAccelVramCache cache(kIoAccelVramCacheCapAppBytes);
    CHECK(cache.cap_bytes() == 256ull * 1024ull * 1024ull);
    const uint64_t bo64m = 64ull * 1024ull * 1024ull;
    CHECK(!cache.can_admit(9u, 3840u, 2160u, 30720u, 300ull << 20));
    CHECK(!cache.record_sighting_and_should_admit(9u, 3840u, 2160u, 30720u, 300ull << 20, 50ull));
    CHECK(cache.can_admit(10u, 3840u, 2160u, 30720u, bo64m));
    CHECK(cache.commit_admitted(10u, 3840u, 2160u, 30720u, bo64m, 100ull));
    CHECK(cache.is_admitted(10u, 3840u, 2160u, 30720u) && cache.used_bytes() == bo64m);
    CHECK(cache.commit_admitted(10u, 3840u, 2160u, 30720u, bo64m, 200ull));
    CHECK(cache.used_bytes() == bo64m);

    /* Triple-buffered 4K HDR RGBA16Float (3x 64 MiB = 192 MiB) stays resident; failed probe MUST NOT evict LRU 10. */
    CHECK(cache.commit_admitted(11u, 3840u, 2160u, 30720u, bo64m, 300ull));
    CHECK(cache.commit_admitted(12u, 3840u, 2160u, 30720u, bo64m, 500ull));
    CHECK(cache.is_admitted(10u, 3840u, 2160u, 30720u) && cache.used_bytes() == 3ull * bo64m);
    CHECK(cache.commit_admitted(13u, 3840u, 2160u, 30720u, bo64m, 650ull));
    CHECK(cache.used_bytes() == 256ull * 1024ull * 1024ull);
    /* Failed selector-59 probe calls can_admit() without commit_admitted(): LRU 10 stays admitted! */
    CHECK(cache.can_admit(99u, 3840u, 2160u, 30720u, bo64m));
    CHECK(cache.is_admitted(10u, 3840u, 2160u, 30720u) && !cache.is_admitted(99u, 3840u, 2160u, 30720u));
    CHECK(cache.used_bytes() == 256ull * 1024ull * 1024ull);
    /* Only an actual commit_admitted() evicts LRU 10. */
    CHECK(cache.commit_admitted(14u, 3840u, 2160u, 30720u, bo64m, 670ull));
    CHECK(!cache.is_admitted(10u, 3840u, 2160u, 30720u));
    CHECK(cache.is_admitted(11u, 3840u, 2160u, 30720u) && cache.is_admitted(14u, 3840u, 2160u, 30720u));
    CHECK(cache.used_bytes() == 256ull * 1024ull * 1024ull);

    /* Recycled iosurface_id 11 with changed geometry evicts stale entry and admits new geometry. */
    CHECK(cache.record_sighting_and_should_admit(11u, 2560u, 1440u, 10240u, bo64m, 700ull));
    CHECK(!cache.is_admitted(11u, 3840u, 2160u, 30720u));
    CHECK(cache.is_admitted(11u, 2560u, 1440u, 10240u));

    /* WS cap = 512 MiB admits larger surfaces. */
    cache.set_cap_bytes(kIoAccelVramCacheCapWsBytes);
    CHECK(cache.cap_bytes() == 512ull * 1024ull * 1024ull);
    cache.set_cap_bytes(kIoAccelVramCacheCapAppBytes);
    CHECK(cache.record_sighting_and_should_admit(700u, 512u, 512u, 2048u, 4ull << 20, 800ull));
    const uint64_t usedBeforeInv = cache.used_bytes();
    CHECK(usedBeforeInv >= (4ull << 20));
    cache.invalidate(700u);
    CHECK(cache.used_bytes() == usedBeforeInv - (4ull << 20));

    /* 4b. Bounded shared host_import cache: exact reuse, planar key separation,
     * recycled-id invalidation, purgeability admission, idle-only eviction, and kill-switch. */
    auto make_host_key = [](uint32_t id, uint32_t plane, uintptr_t base,
                            uint64_t alloc, uint32_t bpr, uint64_t off,
                            uint32_t width, uint32_t height, PixelFormat fmt) {
        NativeHostImportCacheKey key = {};
        key.iosurface_id = id;
        key.plane = plane;
        key.surf_base = base;
        key.alloc_size = alloc;
        key.bytes_per_row = bpr;
        key.plane_offset = off;
        key.width = width;
        key.height = height;
        key.pixel_format = static_cast<uint32_t>(fmt);
        return key;
    };
    int hostDeferredRetires = 0;
    const auto hostRetire = [&hostDeferredRetires](NativeBuffer &bo) {
        ++hostDeferredRetires;
        bo = {};
    };
    const NativeHostImportCacheKey hostY = make_host_key(
        900u, 0u, 0x100000u, 65536ull, 512u, 0ull, 256u, 8u, PixelFormat::R8Unorm);
    const NativeHostImportCacheKey hostUV = make_host_key(
        900u, 1u, 0x100000u, 65536ull, 512u, 8192ull, 128u, 4u, PixelFormat::RG8Unorm);
    NativeHostImportCache hostCache(2ull << 20);
    auto hostYEntry = std::make_shared<NativeHostImportEntry>();
    hostYEntry->buffer.gpu_va = 0x900000u;
    hostYEntry->buffer.size = 65536ull;
    hostYEntry->byte_size = 65536ull;
    hostYEntry->retire_callback = hostRetire;
    CHECK(hostCache.insert(hostY, hostYEntry, 10u) == hostYEntry);
    CHECK(hostCache.lookup(hostY, 11u) == hostYEntry);
    CHECK(hostCache.used_bytes() == 65536ull);

    auto hostUvEntry = std::make_shared<NativeHostImportEntry>();
    hostUvEntry->buffer.gpu_va = 0x910000u;
    hostUvEntry->buffer.size = 65536ull;
    hostUvEntry->byte_size = 65536ull;
    hostUvEntry->retire_callback = hostRetire;
    CHECK(hostCache.insert(hostUV, hostUvEntry, 12u) == hostUvEntry);
    CHECK(hostCache.lookup(hostY, 13u) == hostYEntry &&
              hostCache.lookup(hostUV, 14u) == hostUvEntry && hostCache.active_count() == 2u);

    /* Every recycled-id identity field invalidates only the matching plane entry. */
    for (int field = 0; field < 4; ++field) {
        NativeHostImportCache one(2ull << 20);
        auto oldEntry = std::make_shared<NativeHostImportEntry>();
        oldEntry->buffer.gpu_va = 0x920000u + static_cast<uint64_t>(field) * 0x1000u;
        oldEntry->buffer.size = 65536ull;
        oldEntry->byte_size = 65536ull;
        oldEntry->retire_callback = hostRetire;
        CHECK(one.insert(hostY, oldEntry, 20u));
        NativeHostImportCacheKey changed = hostY;
        if (field == 0) changed.surf_base += 4096u;
        if (field == 1) changed.alloc_size += 4096ull;
        if (field == 2) changed.bytes_per_row += 256u;
        if (field == 3) changed.plane_offset = 256ull;
        CHECK(!one.lookup(changed, 21u) && one.active_count() == 0u);
    }
    NativeHostImportCache strictAlignmentCache(2ull << 20);
    NativeHostImportCacheKey fourByteOnly = hostY;
    fourByteOnly.plane_offset = 4ull;
    CHECK(!strictAlignmentCache.insert(
        fourByteOnly, std::make_shared<NativeHostImportEntry>(), 25u));

    auto volatileEntry = std::make_shared<NativeHostImportEntry>();
    volatileEntry->buffer.gpu_va = 0x930000u;
    volatileEntry->buffer.size = 65536ull;
    volatileEntry->byte_size = 65536ull;
    volatileEntry->cacheable_surface = false;
    CHECK(!hostCache.insert(hostY, volatileEntry, 30u));

    auto heldHost = hostCache.lookup(hostY, 31u);
    CHECK(heldHost && heldHost.use_count() > 1u);
    CHECK(hostCache.flush_idle() == 0u);
    const int retiresBeforeFlush = hostDeferredRetires;
    heldHost.reset();
    hostYEntry.reset();
    hostUvEntry.reset();
    CHECK(hostCache.flush_idle() == 2u && hostDeferredRetires == retiresBeforeFlush + 2);

    NativeHostImportCache envCache(2ull << 20, false);
    CHECK(!envCache.insert(hostY, std::make_shared<NativeHostImportEntry>(), 40u));
    CHECK(native_host_import_cache_env_enabled(nullptr) &&
              native_host_import_cache_env_enabled("") &&
              !native_host_import_cache_env_enabled("1") &&
              native_host_import_cache_byte_cap(false) == (64ull << 20) &&
              native_host_import_cache_byte_cap(true) == (128ull << 20));
    CHECK(::setenv("GARNET_NO_HOST_IMPORT_CACHE", "1", 1) == 0);
    NativeHostImportCache killSwitchCache(
        native_host_import_cache_byte_cap(false),
        native_host_import_cache_env_enabled(std::getenv("GARNET_NO_HOST_IMPORT_CACHE")));
    CHECK(!killSwitchCache.enabled() &&
              !killSwitchCache.insert(hostY, std::make_shared<NativeHostImportEntry>(), 41u));
    CHECK(::unsetenv("GARNET_NO_HOST_IMPORT_CACHE") == 0);

    /* S04-04: a 256B UV offset admits host_import; a 4B-only offset selects CPU mirror. */
    for (uint32_t format : {kIosFourccNV12_420v, kIosFourccP010_x420}) {
        const bool p010Format = format == kIosFourccP010_x420;
        const uint32_t yBpr = p010Format ? 1024u : 512u;
        const uint32_t uvBpr = p010Format ? 1024u : 512u;
        const uint64_t yBytes = static_cast<uint64_t>(yBpr) * 256u;
        const uint64_t uvBytes = static_cast<uint64_t>(uvBpr) * 128u;
        const auto admitted = plan_planar_ycbcr_iosurface(
            ctx, format, 512u, 256u, yBpr, uvBpr, yBytes, yBytes + uvBytes);
        CHECK(admitted.valid && admitted.host_import_admitted &&
              admitted.backing_path == IoSurfaceBackingPath::HostImport &&
              !admitted.cpu_mirror_fallback);
        const auto admittedActual = plan_planar_ycbcr_iosurface(
            ctx, format, 512u, 256u, yBpr, uvBpr, yBytes, yBytes + uvBytes,
            0x100000u, 0x100000u + static_cast<uintptr_t>(yBytes));
        CHECK(admittedActual.valid && admittedActual.host_import_admitted &&
              admittedActual.backing_path == IoSurfaceBackingPath::HostImport);
        const auto mirror = plan_planar_ycbcr_iosurface(
            ctx, format, 512u, 256u, yBpr, uvBpr, yBytes + 4ull, yBytes + 4ull + uvBytes);
        CHECK(mirror.valid && !mirror.host_import_admitted && mirror.cpu_mirror_fallback &&
              mirror.backing_path == IoSurfaceBackingPath::CpuMirror);
        const auto mirrorActual = plan_planar_ycbcr_iosurface(
            ctx, format, 512u, 256u, yBpr, uvBpr, yBytes + 4ull, yBytes + 4ull + uvBytes,
            0x100000u, 0x100000u + static_cast<uintptr_t>(yBytes + 4ull));
        CHECK(mirrorActual.valid && !mirrorActual.host_import_admitted &&
              mirrorActual.backing_path == IoSurfaceBackingPath::CpuMirror);
    }

    /* 4c. Real shared backing cache: exact key hits retain the BO/layout/anchor and
     * share the selector-60 state mutex across texture wrappers. */
    int deferredRetires = 0;
    const auto retire = [&deferredRetires](NativeBuffer &bo) {
        ++deferredRetires;
        bo = {};
    };
    NativeIoAccelVramCache backingCache(2ull << 20);
    NativeIoAccelVramCacheKey keyA = {};
    keyA.iosurface_id = 100u;
    keyA.plane = 0u;
    keyA.width = 256u;
    keyA.height = 256u;
    keyA.stride_bytes = 1024u;
    keyA.alloc_size = 1ull << 20;
    keyA.pixel_format = static_cast<uint32_t>(PixelFormat::BGRA8Unorm);
    keyA.usage = kMtlTexUsageShaderRead | kMtlTexUsageRenderTarget;
    keyA.swizzle = 0x0123u;
    auto entryA = std::make_shared<NativeIoAccelVramEntry>();
    entryA->key = keyA;
    entryA->byte_size = 1ull << 20;
    entryA->buffer.gpu_va = 0x100000u;
    entryA->buffer.size = entryA->byte_size;
    entryA->ioaccel_resource_id = 55u;
    entryA->sync_state = std::make_shared<IoAccelVramSurfaceState>();
    entryA->sync_mutex = std::make_shared<std::mutex>();
    entryA->retire_callback = retire;
    auto cachedA = backingCache.insert(keyA, entryA, 10u);
    CHECK(cachedA == entryA);
    CHECK(backingCache.lookup(keyA, 11u) == entryA);
    CHECK(cachedA->buffer.gpu_va == 0x100000u && cachedA->ioaccel_resource_id == 55u);
    CHECK(cachedA->sync_state && cachedA->sync_mutex);

    NativeIoAccelVramCacheKey keyARecycled = keyA;
    keyARecycled.width = 512u;
    keyARecycled.stride_bytes = 2048u;
    keyARecycled.alloc_size = 2ull << 20;
    auto entryRecycled = std::make_shared<NativeIoAccelVramEntry>();
    entryRecycled->key = keyARecycled;
    entryRecycled->byte_size = 1ull << 20;
    entryRecycled->buffer.gpu_va = 0x200000u;
    entryRecycled->buffer.size = entryRecycled->byte_size;
    entryRecycled->retire_callback = retire;
    CHECK(backingCache.insert(keyARecycled, entryRecycled, 12u) == entryRecycled);
    CHECK(!backingCache.lookup(keyA, 13u));
    CHECK(backingCache.lookup(keyARecycled, 14u) == entryRecycled);
    CHECK(deferredRetires == 0); /* entryA is still held by cachedA */
    entryRecycled.reset();

    /* A live wrapper (use_count > 1) is never evicted; once released, LRU idle
     * eviction calls the injected retire callback outside the cache lock. */
    auto liveRecycled = backingCache.lookup(keyARecycled, 15u);
    CHECK(liveRecycled && liveRecycled.use_count() > 1u);
    CHECK(backingCache.flush_idle() == 0u);
    CHECK(backingCache.lookup(keyARecycled, 16u) == liveRecycled);
    liveRecycled.reset();
    CHECK(backingCache.flush_idle() == 1u);
    CHECK(deferredRetires == 1);
    cachedA.reset();
    entryA.reset();
    CHECK(deferredRetires == 2); /* recycled-id invalidation retired the old idle entry */

    /* LRU chooses the oldest idle entry and leaves an externally held entry alone. */
    NativeIoAccelVramCache lruCache(2ull << 20);
    NativeIoAccelVramCacheKey keyB = keyA;
    keyB.iosurface_id = 101u;
    NativeIoAccelVramCacheKey keyC = keyA;
    keyC.iosurface_id = 102u;
    NativeIoAccelVramCacheKey keyD = keyA;
    keyD.iosurface_id = 103u;
    auto make_entry = [&retire](const NativeIoAccelVramCacheKey &key) {
        auto e = std::make_shared<NativeIoAccelVramEntry>();
        e->key = key;
        e->byte_size = 1ull << 20;
        e->buffer.gpu_va = 0x300000u + key.iosurface_id * 0x1000u;
        e->buffer.size = e->byte_size;
        e->retire_callback = retire;
        return e;
    };
    CHECK(lruCache.insert(keyB, make_entry(keyB), 20u));
    CHECK(lruCache.insert(keyC, make_entry(keyC), 21u));
    auto heldC = lruCache.lookup(keyC, 22u);
    CHECK(heldC && lruCache.insert(keyD, make_entry(keyD), 23u));
    CHECK(!lruCache.lookup(keyB, 24u));
    CHECK(lruCache.lookup(keyC, 25u) == heldC);
    heldC.reset();
    CHECK(lruCache.flush_idle() == 2u);

    /* Small surfaces reach the idle limit long before the byte limit. Ones in use do not count. */
    NativeIoAccelVramCache iconCache(1ull << 30);
    iconCache.set_idle_limit(surface_cache_idle_limit(false));
    auto iconKey = [&keyA](uint32_t id) { auto k = keyA; k.iosurface_id = id; return k; };
    std::vector<std::shared_ptr<NativeIoAccelVramEntry>> usedIcons;
    for (uint32_t i = 0u; i < 40u; ++i)
        usedIcons.push_back(iconCache.insert(iconKey(1000u + i), make_entry(iconKey(1000u + i)), 1u));
    for (uint32_t i = 0u; i < 500u; ++i)
        CHECK(iconCache.insert(iconKey(2000u + i), make_entry(iconKey(2000u + i)), 2u + i));
    CHECK(iconCache.active_count() <= 40u + kSurfaceCacheIdleApp + 1u);
    CHECK(iconCache.lookup(iconKey(2499u), 600u) && !iconCache.lookup(iconKey(2000u), 600u));
    CHECK(iconCache.lookup(iconKey(1000u), 600u) == usedIcons[0]);
    CHECK(iconCache.used_bytes() == static_cast<uint64_t>(iconCache.active_count()) << 20);
    /* Idle surfaces also leave after the time limit. */
    CHECK(iconCache.insert(iconKey(3000u), make_entry(iconKey(3000u)), 10ull + 2ull * kSurfaceCacheIdleTtlNs));
    CHECK(iconCache.active_count() == 41u);
    usedIcons.clear();

    /* Cache caps keep the app/WindowServer churn floors while scaling with VRAM. */
    CHECK(native_ioaccel_vram_cache_byte_cap_for_vram(1ull, false) == (64ull << 20));
    CHECK(native_ioaccel_vram_cache_byte_cap_for_vram(1ull, true) == (128ull << 20));
    CHECK(native_ioaccel_vram_cache_byte_cap_for_vram(8ull << 30, false) >= (64ull << 20));
    CHECK(::setenv("GARNET_NO_IOACCEL_VRAM_CACHE", "1", 1) == 0);
    CHECK(!native_ioaccel_vram_cache_env_enabled(std::getenv("GARNET_NO_IOACCEL_VRAM_CACHE")));
    CHECK(native_ioaccel_vram_cache_env_enabled(nullptr));
    NativeIoAccelVramCache disabledCache(
        2ull << 20, native_ioaccel_vram_cache_env_enabled(
                        std::getenv("GARNET_NO_IOACCEL_VRAM_CACHE")));
    CHECK(!disabledCache.lookup(keyA, 30u));
    CHECK(!disabledCache.insert(keyA, make_entry(keyA), 30u));
    CHECK(::unsetenv("GARNET_NO_IOACCEL_VRAM_CACHE") == 0);

    /* S04-05: selector-59 admission is full-plane only; sub-region descriptors
     * may still use the host-import fallback but cannot enter this cache. */
    CHECK(ioaccel_vram_plane_geometry_exact(256u, 256u, 256u, 256u));
    CHECK(!ioaccel_vram_plane_geometry_exact(128u, 256u, 256u, 256u));
    CHECK(!ioaccel_vram_plane_geometry_exact(256u, 128u, 256u, 256u));

    /* 4a. Cached host_import seed-tracking coherency against ioaccel_vram producers. */
    HostImportSurfaceState hi{};
    CHECK(hi.needs_pageoff_for_read(false, 1u));
    CHECK(!hi.needs_pageoff_for_read(true, 1u));
    hi.init_from_locked_seed(10u);
    CHECK(hi.seed_valid && hi.synced_seed == 10u);
    CHECK(hi.consume_gl2_inv());
    CHECK(!hi.consume_gl2_inv());
    CHECK(!hi.needs_pageoff_for_read(false, 10u));
    CHECK(hi.needs_pageoff_for_read(false, 11u));
    CHECK(!hi.needs_pageoff_for_read(true, 11u));
    hi.apply_pageoff_seed(11u);
    CHECK(hi.synced_seed == 11u && hi.consume_gl2_inv() && !hi.needs_pageoff_for_read(false, 11u));
    hi.apply_write_seed(12u);
    CHECK(hi.synced_seed == 12u && !hi.consume_gl2_inv() && !hi.needs_pageoff_for_read(false, 12u));
    /* Seed zero is the never-locked mirror/host_import sentinel: a read must
     * take the IOSurface read lock even when the cached wrapper agrees on 0. */
    HostImportSurfaceState zero_seed{};
    zero_seed.init_from_locked_seed(0u);
    CHECK(zero_seed.needs_pageoff_for_read(false, 0u));
    CHECK(!zero_seed.needs_pageoff_for_read(true, 0u));
    /* Transient pageoff failure emits one-shot GL2_INV and avoids spinning on unchanged seed. */
    CHECK(hi.needs_pageoff_for_read(false, 13u));
    hi.apply_pageoff_failed(13u);
    CHECK(hi.consume_gl2_inv() && !hi.consume_gl2_inv());
    CHECK(!hi.needs_pageoff_for_read(false, 13u));
    CHECK(hi.needs_pageoff_for_read(false, 14u));

    /* 4b. Linear vram_pitch & tiled total_size <= bo_size bounds check. */
    uint32_t linPitchPx = 0u;
    uint64_t linSliceBytes = 0ull;
    CHECK(validate_ioaccel_vram_layout_bounds(
        true, 300u, 200u, 4u, 0ull, 1280u, 256000ull, &linPitchPx, &linSliceBytes));
    CHECK(linPitchPx == 320u && linSliceBytes == 256000ull);
    CHECK(!validate_ioaccel_vram_layout_bounds(true, 300u, 200u, 4u, 0ull, 1024u, 256000ull));
    CHECK(!validate_ioaccel_vram_layout_bounds(true, 300u, 200u, 4u, 0ull, 1282u, 300000ull));
    CHECK(!validate_ioaccel_vram_layout_bounds(true, 300u, 200u, 4u, 0ull, 1280u, 255999ull));
    CHECK(validate_ioaccel_vram_layout_bounds(false, 256u, 256u, 4u, 262144ull, 0u, 262144ull));
    CHECK(!validate_ioaccel_vram_layout_bounds(false, 256u, 256u, 4u, 262145ull, 0u, 262144ull));

    /* 5. Selector 59/60 state machine: PAGEON_DONE -> GL2 inv, SKIP_PAGEON/FOR_WRITE/PUBLISH_WRITE. */
    IoAccelVramSurfaceState st{};
    st.iosurface_id = 77u;
    st.ioaccel_resource_id = 99u;
    uint32_t pitch64k = 0u, h64k = 0u;
    uint64_t bytes64k = 0ull;
    CHECK(gfx12_64k_2d_layout(256u, 256u, 4u, &pitch64k, &h64k, &bytes64k));
    const uint32_t rawStatus =
        (kAddr3_64KB_2D << kIoAccelStatusSwizzleShift) |
        kIoAccelStatusDccBit |
        (static_cast<uint32_t>(DccMaxBlock::Block128B) << kIoAccelStatusDccMaxBlkShift) |
        kIoAccelStatusPageonDoneBit;
    CHECK(st.apply_import_result(rawStatus, 3u, true, true, 256u, 256u, 4u, pitch64k, bytes64k));
    CHECK(st.swizzle_mode == kAddr3_64KB_2D && st.dcc_enabled &&
          st.dcc_max_block == DccMaxBlock::Block128B && st.synced_seed == 3u && st.vram_valid);
    CHECK(st.consume_gl2_inv());
    CHECK(!st.consume_gl2_inv()); /* Consumed once */

    CHECK(IoAccelVramSurfaceState::build_sync_seed_flags(true, true) ==
          (kIoAccelSyncFlagSkipPageon | kIoAccelSyncFlagForWrite));
    CHECK(IoAccelVramSurfaceState::build_sync_seed_flags(false, false) == 0u);
    uint32_t retryFlags[3] = {};
    const size_t retryCount = ioaccel_sync_retry_flag_sequence(
        kIoAccelSyncFlagSkipPageon | kIoAccelSyncFlagForWrite, retryFlags);
    CHECK(retryCount == 3u && retryFlags[0] == (kIoAccelSyncFlagSkipPageon | kIoAccelSyncFlagForWrite) &&
          retryFlags[1] == kIoAccelSyncFlagSkipPageon && retryFlags[2] == 0u);
    CHECK(ioaccel_sync_retryable_bad_argument(-EINVAL, 0u));
    CHECK(ioaccel_sync_retryable_bad_argument(0, 4u));
    CHECK(!ioaccel_sync_retryable_bad_argument(0, 5u));
    st.apply_sync_seed_result(kIoAccelSyncOutPageonDone | kIoAccelSyncOutVramValid, 4u);
    CHECK(st.synced_seed == 4u && st.consume_gl2_inv() && !st.consume_gl2_inv());
    st.note_gpu_write_submitted();
    CHECK(st.gpu_dirty && st.requires_cpu_read_sync());
    st.apply_publish_write_ok(5u);
    CHECK(!st.gpu_dirty && st.synced_seed == 5u);
    st.mark_cached_reuse_needs_gl2_inv();
    CHECK(st.consume_gl2_inv());
    CHECK(!st.consume_gl2_inv());
    /* DCC surface still requires CPU sync contract before readback. */
    CHECK(st.requires_cpu_read_sync());
    st.dcc_enabled = false;
    st.note_cpu_sync_completed();
    CHECK(!st.requires_cpu_read_sync());

    /* 6. Issue #21 GttOnly mirror placement, host_import fallback eligibility, and drawable present mode. */
    CHECK(iosurface_mirror_uses_gtt_only(BarClass::FullBar));
    CHECK(iosurface_mirror_uses_gtt_only(BarClass::SmallBar));
    CHECK(iosurface_host_import_eligible(4096ull * 1024ull, 1024u, 0x100000ull));
    CHECK(!iosurface_host_import_eligible(4096ull * 1024ull, 1024u, 0x100040ull));
    CHECK(!iosurface_host_import_eligible(4096ull * 1024ull, 300u, 0x100000ull));
    CHECK(!iosurface_host_import_eligible(kMaxHostImportSpanBytes + 4096ull, 1024u, 0x100000ull));
    CHECK(resolve_drawable_present_sync_mode(true, true, false) ==
          DrawablePresentSyncMode::IoAccelVramPublishOnly);
    CHECK(resolve_drawable_present_sync_mode(true, false, true) ==
          DrawablePresentSyncMode::HostImportZeroCopy);
    CHECK(resolve_drawable_present_sync_mode(true, false, false) ==
          DrawablePresentSyncMode::LinearMirrorCopy);

    /* 7. Planar NV12/P010 UV-plane zero-copy host_import eligibility (4096B surfBase + 256B planeOff). */
    {
        const uintptr_t surfBase = 0x100000u;
        const uintptr_t uvPlaneBase = surfBase + 7680u; /* 30 * 256B: 256B-aligned, NOT 4096B-aligned */
        size_t outOff = 0u;
        CHECK(!iosurface_host_import_allowed(
            IoSurfaceBackingPath::HostImport, 65536ull, 512u, 2u, uvPlaneBase));
        CHECK(iosurface_planar_host_import_allowed(
                  IoSurfaceBackingPath::HostImport, 65536ull, 512u, 2u,
                  surfBase, uvPlaneBase, 16384ull, &outOff) &&
              outOff == 7680u);
        CHECK(!iosurface_planar_host_import_allowed(
            IoSurfaceBackingPath::HostImport, 65536ull, 512u, 2u,
            surfBase + 256u, uvPlaneBase, 16384ull, &outOff));
        CHECK(!iosurface_planar_host_import_allowed(
            IoSurfaceBackingPath::HostImport, 65536ull, 512u, 2u,
            surfBase, surfBase + 128u, 16384ull, &outOff));
        CHECK(!iosurface_planar_host_import_allowed(
            IoSurfaceBackingPath::HostImport, 16384ull, 512u, 2u,
            surfBase, uvPlaneBase, 16384ull, &outOff));
        CHECK(!iosurface_planar_host_import_allowed(
            IoSurfaceBackingPath::Rejected, 65536ull, 512u, 2u,
            surfBase, uvPlaneBase, 16384ull, &outOff));
        CHECK(!iosurface_planar_host_import_allowed(
            IoSurfaceBackingPath::HostImport, 65536ull, 300u, 2u,
            surfBase, uvPlaneBase, 16384ull, &outOff));
        CHECK(!iosurface_planar_host_import_allowed(
            IoSurfaceBackingPath::HostImport, 65536ull, 512u, 2u,
            surfBase, surfBase + 4u, 16384ull, &outOff));
        CHECK(iosurface_planar_cpu_mirror_allowed(
                  IoSurfaceBackingPath::CpuMirror, 65536ull, 512u, 2u,
                  surfBase, surfBase + 4u, 16384ull, &outOff) &&
              outOff == 4u);
        CHECK(!iosurface_planar_cpu_mirror_allowed(
            IoSurfaceBackingPath::HostImport, 65536ull, 512u, 2u,
            surfBase, surfBase + 4u, 16384ull, &outOff));

        /* Timed drawable presentation mode and delay calculation. */
        CHECK(resolve_drawable_present_mode(0.0, 0.0) == DrawablePresentMode::Immediate);
        CHECK(resolve_drawable_present_mode(-1.0, 0.0) == DrawablePresentMode::Immediate);
        CHECK(resolve_drawable_present_mode(12.5, 0.0) == DrawablePresentMode::AtTime);
        CHECK(resolve_drawable_present_mode(12.5, 0.008) == DrawablePresentMode::AfterMinimumDuration);
        CHECK(resolve_drawable_present_mode(std::numeric_limits<double>::quiet_NaN(), 0.0) ==
              DrawablePresentMode::Immediate);
        CHECK(resolve_drawable_present_mode(0.0, std::numeric_limits<double>::infinity()) ==
              DrawablePresentMode::Immediate);

        double targetSec = 0.0;
        CHECK(compute_drawable_present_delay_ns(10.0, 0.0, 0.0, targetSec) == 0 && targetSec == 10.0);
        CHECK(compute_drawable_present_delay_ns(10.0, 9.5, 0.0, targetSec) == 0 && targetSec == 9.5);
        CHECK(compute_drawable_present_delay_ns(10.0, 10.00625, 0.0, targetSec) == 6250000 &&
              targetSec == 10.00625);
        CHECK(compute_drawable_present_delay_ns(10.0, 0.0, 0.016, targetSec) == 16000000 &&
              targetSec > 10.0159 && targetSec < 10.0161);
        CHECK(compute_drawable_present_delay_ns(10.0, 1e20, 0.0, targetSec) ==
              std::numeric_limits<int64_t>::max());
    }

    ++g_suites_passed;
    return 0;
}

} // namespace

int main() {
    if (test_dcn_dml_parity_and_planar_all_skus() != 0)
        return 1;
    if (test_issue21_ws_gate_and_gl_bridge() != 0)
        return 1;
    if (test_nmairpk1_pack_and_seatbelt_fallback() != 0)
        return 1;
    if (test_ioaccel_vram_zerocopy_state_machine_and_caches() != 0)
        return 1;
    std::printf(
        "test_native_m2_iosurface: %d/4 suites PASS (all 6 RDNA 4 SKUs, DCN 4.01 DML parity, "
        "planar NV12/P010, Issue #21 GTT_ONLY/MOVNTDQA/neg-cache, commitAndHold, "
        "GARNET_AIR_ACO_WS gate, GL drawable handoff, NMAIRPK1, and ioaccel_vram zero-copy state machine verified; movntdqa=%d)\n",
        g_suites_passed, wc_streaming_uses_movntdqa() ? 1 : 0);
    return 0;
}
