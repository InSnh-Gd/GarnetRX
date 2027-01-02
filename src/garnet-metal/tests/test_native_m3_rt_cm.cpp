/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m3_rt_cm.cpp - Offline ASan+UBSan regression tests for pure-native
 * RT curves and primitive/instance motion blur gates, sidecar header layouts
 * ('RTCV', 'RTMG', 'RTMT'), expand-pass push-constant packing (64B/64B/88B),
 * and fail-closed validation (including combined motion-curve rejection).
 */
#include "native/gm_native_rt_cm_pure.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
            ++g_fail;                                                              \
            return;                                                                \
        }                                                                          \
    } while (0)

using namespace gm::native::rt;

static void test_gates_and_sidecar_slot() {
    /* Default-ON with explicit "0" kill-switch; WindowServer always false; rt_ready required. */
    CHECK(native_rt_curves_enabled(nullptr), "curves default ON");
    CHECK(native_rt_curves_enabled(""), "curves empty env ON");
    CHECK(!native_rt_curves_enabled("0"), "curves env=0 kill-switch OFF");
    CHECK(native_rt_curves_enabled("1"), "GARNET_RT_CURVES=1 keeps curves ON");

    CHECK(!native_rt_curves_ready(true, "1", true), "WS forces curves ready=false");
    CHECK(!native_rt_curves_ready(true, nullptr, true), "WS default forces curves ready=false");
    CHECK(!native_rt_curves_ready(false, "1", false), "rt_ready=false forces curves ready=false");
    CHECK(native_rt_curves_ready(false, nullptr, true), "non-WS default enables curves");
    CHECK(!native_rt_curves_ready(false, "0", true), "non-WS env=0 disables curves");
    CHECK(native_rt_curves_ready(false, "1", true), "non-WS + env=1 + rt_ready enables curves");

    CHECK(native_rt_motion_enabled(nullptr), "motion default ON");
    CHECK(native_rt_motion_enabled(""), "motion empty env ON");
    CHECK(!native_rt_motion_enabled("0"), "motion env=0 kill-switch OFF");
    CHECK(native_rt_motion_enabled("1"), "GARNET_RT_MOTION=1 keeps motion ON");

    CHECK(!native_rt_motion_ready(true, "1", true), "WS forces motion ready=false");
    CHECK(!native_rt_motion_ready(true, nullptr, true), "WS default forces motion ready=false");
    CHECK(!native_rt_motion_ready(false, "1", false), "rt_ready=false forces motion ready=false");
    CHECK(native_rt_motion_ready(false, nullptr, true), "non-WS default enables motion");
    CHECK(!native_rt_motion_ready(false, "0", true), "non-WS env=0 disables motion");
    CHECK(native_rt_motion_ready(false, "1", true), "non-WS + env=1 + rt_ready enables motion");

    static_assert(kNativeRtSidecarSlot == 30u && kNativeRtSidecarSlot < 31u,
                  "sidecar slot must fit inside Stage Table [0..30]");
    ++g_pass;
}

static void test_sidecar_header_layouts() {
    /* Byte-for-byte parity with garnet_rt_curves.h, garnet_rt_motion.h, and NMA rt_cm ABI. */
    static_assert(sizeof(NativeRtCurveMetaHeader) == 48u, "RTCV header == 48B");
    static_assert(offsetof(NativeRtCurveMetaHeader, magic) == 0u, "RTCV magic@0");
    static_assert(offsetof(NativeRtCurveMetaHeader, curve_type) == 4u, "RTCV curve_type@4");
    static_assert(offsetof(NativeRtCurveMetaHeader, curve_basis) == 8u, "RTCV curve_basis@8");
    static_assert(offsetof(NativeRtCurveMetaHeader, curve_end_caps) == 12u, "RTCV end_caps@12");
    static_assert(offsetof(NativeRtCurveMetaHeader, segment_count) == 20u, "RTCV seg_count@20");
    static_assert(offsetof(NativeRtCurveMetaHeader, sub_splits) == 24u, "RTCV sub_splits@24");
    static_assert(offsetof(NativeRtCurveMetaHeader, seg_table_off) == 32u, "RTCV seg_table_off@32");
    static_assert(offsetof(NativeRtCurveMetaHeader, sub_map_off) == 40u, "RTCV sub_map_off@40");
    static_assert(sizeof(NativeRtCurveSegGpu) == 80u, "curve seg == 80B");
    static_assert(offsetof(NativeRtCurveSegGpu, t0) == 64u, "curve seg t0@64");
    static_assert(offsetof(NativeRtCurveSegGpu, t1) == 68u, "curve seg t1@68");
    static_assert(offsetof(NativeRtCurveSegGpu, segment_id) == 72u, "curve seg id@72");
    static_assert(offsetof(NativeRtCurveSegGpu, geom_index) == 76u, "curve seg geom@76");

    static_assert(sizeof(NativeRtMotionGeomHeader) == 48u, "RTMG header == 48B");
    static_assert(offsetof(NativeRtMotionGeomHeader, magic) == 0u, "RTMG magic@0");
    static_assert(offsetof(NativeRtMotionGeomHeader, geom_kind) == 4u, "RTMG geom_kind@4");
    static_assert(offsetof(NativeRtMotionGeomHeader, keyframe_count) == 8u, "RTMG kf_count@8");
    static_assert(offsetof(NativeRtMotionGeomHeader, prim_count) == 12u, "RTMG prim_count@12");
    static_assert(offsetof(NativeRtMotionGeomHeader, start_border) == 16u, "RTMG start_border@16");
    static_assert(offsetof(NativeRtMotionGeomHeader, end_border) == 20u, "RTMG end_border@20");
    static_assert(offsetof(NativeRtMotionGeomHeader, start_time) == 24u, "RTMG start_time@24");
    static_assert(offsetof(NativeRtMotionGeomHeader, end_time) == 28u, "RTMG end_time@28");
    static_assert(offsetof(NativeRtMotionGeomHeader, data_off) == 32u, "RTMG data_off@32");
    static_assert(offsetof(NativeRtMotionGeomHeader, prim_stride) == 40u, "RTMG prim_stride@40");

    static_assert(sizeof(NativeRtMotionTlasHeader) == 32u, "RTMT header == 32B");
    static_assert(offsetof(NativeRtMotionTlasHeader, inst_meta_off) == 16u, "RTMT inst_meta_off@16");
    static_assert(offsetof(NativeRtMotionTlasHeader, xform_data_off) == 24u, "RTMT xform_data_off@24");
    static_assert(sizeof(NativeRtMotionTlasInst) == 64u, "motion_tlas_inst == 64B");

    static_assert(sizeof(NativeRtCurveExpandPc) == 64u, "CurvesExpand PC == 64B");
    static_assert(sizeof(NativeRtMotionBlasExpandPc) == 64u, "MotionBlasExpand PC == 64B");
    static_assert(sizeof(NativeRtMotionTlasExpandPc) == 88u, "MotionTlasExpand PC == 88B");
    static_assert(offsetof(NativeRtMotionTlasExpandPc, xform_count_addr) == 80u,
                  "MotionTlasExpand xform_count_addr@80");

    NativeRtCurveMetaHeader ch{};
    std::string err;
    NativeRtCurveGeomInput ci{};
    ci.curve_type = kRtCurveTypeRound;
    ci.curve_basis = kRtCurveBasisBezier;
    ci.end_caps = kRtCurveEndCapsSphere;
    ci.segment_cp_count = 4u;
    ci.segment_count = 8u;
    ci.control_point_count = 32u;
    ci.cp_stride = 16u;
    ci.rad_stride = 4u;
    ci.geom_index = 0u;
    CHECK(pack_curve_meta_header(ci, 64ull, 0ull, ch, err), "pack valid RTCV header");
    CHECK(ch.magic == kRtCurveMetaMagic && ch.sub_splits == 2u && ch.seg_table_off == 64ull,
          "RTCV header magic/sub_splits/offset");

    NativeRtMotionGeomHeader mh{};
    NativeRtMotionGeomInput mi{};
    mi.geom_kind = kRtMotionGeomTriangles;
    mi.keyframe_count = 2u;
    mi.prim_count = 4u;
    mi.start_border = kRtMotionBorderClamp;
    mi.end_border = kRtMotionBorderVanish;
    mi.start_time = 0.0f;
    mi.end_time = 1.0f;
    mi.src_stride = 12u;
    CHECK(pack_motion_geom_header(mi, 64ull, mh, err), "pack valid RTMG triangle header");
    CHECK(mh.magic == kRtMotionGeomMagic && mh.prim_stride == kRtMotionTriStride,
          "RTMG triangle header magic/stride=36");

    NativeRtMotionGeomInput aabb_mi = mi;
    aabb_mi.geom_kind = kRtMotionGeomAabbs;
    aabb_mi.src_stride = 24u;
    CHECK(pack_motion_geom_header(aabb_mi, 64ull, mh, err), "pack valid RTMG AABB header");
    CHECK(mh.prim_stride == kRtMotionAabbStride, "RTMG AABB stride=24");

    NativeRtMotionTlasHeader th{};
    CHECK(pack_motion_tlas_header(4u, 0u, 8u, 64ull, 320ull, th, err), "pack valid RTMT header");
    CHECK(th.magic == kRtMotionTlasMagic && th.inst_meta_off == 64ull && th.xform_data_off == 320ull,
          "RTMT header fields");

    ++g_pass;
}

static void test_expand_pcs_and_fail_closed_validation() {
    std::string err;

    /* Valid CurvesExpand 64B PC packing. */
    NativeRtCurveGeomInput ci{};
    ci.curve_type = kRtCurveTypeFlat;
    ci.curve_basis = kRtCurveBasisLinear;
    ci.end_caps = kRtCurveEndCapsNone;
    ci.segment_cp_count = 2u;
    ci.segment_count = 5u;
    ci.control_point_count = 10u;
    ci.cp_stride = 12u;
    ci.rad_stride = 4u;
    ci.cp_fmt = 2u;  /* Float3 */
    ci.rad_fmt = 1u; /* Float */
    ci.idx_type = 0u;
    ci.geom_index = 1u;
    NativeRtCurveExpandPc cpc{};
    CHECK(pack_curve_expand_pc(ci, 0x1000ull, 0x2000ull, 0ull, 0x3000ull, 0x4000ull, cpc, err),
          "pack CurvesExpand PC");
    CHECK(cpc.segment_count == 5u && cpc.cp_stride == 12u && cpc.rad_stride == 4u &&
              ((cpc.packed_flags >> 20u) & 0xFu) == 1u /* linear sub_splits=1 */,
          "CurvesExpand PC fields and packed_flags");

    /* Invalid curve inputs fail closed. */
    {
        NativeRtCurveGeomInput bad = ci;
        bad.curve_type = 2u;
        CHECK(!validate_curve_geom_input(bad, err), "bad curve_type rejected");
        bad = ci;
        bad.curve_basis = 4u;
        CHECK(!validate_curve_geom_input(bad, err), "bad curve_basis rejected");
        bad = ci;
        bad.end_caps = 3u;
        CHECK(!validate_curve_geom_input(bad, err), "bad end_caps rejected");
        bad = ci;
        bad.segment_cp_count = 3u; /* Linear requires 2 */
        CHECK(!validate_curve_geom_input(bad, err), "bad linear segment_cp_count rejected");
        bad = ci;
        bad.segment_count = 0u;
        CHECK(!validate_curve_geom_input(bad, err), "zero segment_count rejected");
        bad = ci;
        bad.cp_stride = 0u;
        CHECK(!validate_curve_geom_input(bad, err), "zero cp_stride rejected");
        bad = ci;
        bad.rad_stride = 0u;
        CHECK(!validate_curve_geom_input(bad, err), "zero rad_stride rejected");
        bad = ci;
        bad.cp_fmt = kRtCurveCpFmtMax + 1u; /* e.g. raw MTLAttributeFormatFloat3(30) & 0xF */
        CHECK(!validate_curve_geom_input(bad, err), "out-of-range curve cp_fmt rejected");
        bad = ci;
        bad.rad_fmt = kRtCurveRadFmtMax + 1u;
        CHECK(!validate_curve_geom_input(bad, err), "out-of-range curve rad_fmt rejected");
        bad = ci;
        bad.idx_type = kRtIdxTypeMax + 1u;
        CHECK(!validate_curve_geom_input(bad, err), "out-of-range curve idx_type rejected");
    }

    /* Motion BLAS 64B PC packing & combined motion-curve rejection. */
    NativeRtMotionGeomInput mi{};
    mi.geom_kind = kRtMotionGeomTriangles;
    mi.keyframe_count = 3u;
    mi.prim_count = 7u;
    mi.start_border = kRtMotionBorderClamp;
    mi.end_border = kRtMotionBorderClamp;
    mi.start_time = 0.0f;
    mi.end_time = 1.0f;
    mi.src_stride = 16u;
    mi.vfmt = 2u;
    mi.kf_stride16 = true;
    NativeRtMotionBlasExpandPc mpc{};
    CHECK(pack_motion_blas_expand_pc(mi, 0x1000ull, 0ull, 0ull, 0x2000ull, 0x3000ull, 0x4000ull, mpc, err),
          "pack MotionBlasExpand PC");
    CHECK(mpc.prim_count == 7u && mpc.keyframe_count == 3u &&
              (mpc.packed_flags & kRtMotionFlagKfStride16) != 0u,
          "MotionBlasExpand PC fields & stride16 bit");

    /* Invalid motion inputs & combined motion-curve fail closed honestly. */
    {
        NativeRtMotionGeomInput bad = mi;
        bad.keyframe_count = 1u;
        CHECK(!validate_motion_geom_input(bad, err), "motion keyframes < 2 rejected");
        bad = mi;
        bad.start_time = 2.0f;
        bad.end_time = 1.0f;
        CHECK(!validate_motion_geom_input(bad, err), "start_time > end_time rejected");
        bad = mi;
        bad.start_border = 2u;
        CHECK(!validate_motion_geom_input(bad, err), "invalid start_border rejected");
        bad = mi;
        bad.geom_kind = kRtMotionGeomCurves;
        CHECK(!validate_motion_geom_input(bad, err),
              "combined motion-curve geometry must fail closed honestly");
        bad = mi;
        bad.vfmt = kRtVfmtMax + 1u;
        CHECK(!validate_motion_geom_input(bad, err), "out-of-range motion vfmt rejected");
        bad = mi;
        bad.idx_type = kRtIdxTypeMax + 1u;
        CHECK(!validate_motion_geom_input(bad, err), "out-of-range motion idx_type rejected");
    }

    /* Motion TLAS 88B PC packing. */
    NativeRtMotionTlasExpandPc tpc{};
    CHECK(pack_motion_tlas_expand_pc(0x1000ull, 0x2000ull, 0x3000ull, 0ull,
                                     0x4000ull, 0x5000ull, 0x6000ull, 0ull,
                                     3u, 64u, 2u, 6u, 0u, tpc, err),
          "pack MotionTlasExpand PC");
    CHECK(tpc.max_count == 3u && tpc.blas_count == 2u && tpc.xform_count == 6u,
          "MotionTlasExpand PC fields");
    CHECK(!pack_motion_tlas_expand_pc(0x1000ull, 0x2000ull, 0x3000ull, 0ull,
                                      0x4000ull, 0x5000ull, 0ull, 0ull,
                                      3u, 64u, 2u, 6u, 0u, tpc, err),
          "zero unit_box_blas_bda rejected");

    ++g_pass;
}

static void test_tlas_sidecar_table_rtts() {
    static_assert(sizeof(NativeRtTlasSidecarTableHeader) == 16u, "RTTS header size");
    static_assert(offsetof(NativeRtTlasSidecarTableHeader, magic) == 0u, "magic offset");
    static_assert(offsetof(NativeRtTlasSidecarTableHeader, instance_count) == 4u, "instance_count offset");
    static_assert(offsetof(NativeRtTlasSidecarTableHeader, reserved) == 8u, "reserved offset");

    std::vector<uint8_t> table;
    bool any = true;

    /* No BLAS has a sidecar -> succeeds with out_any_sidecar=false and empty table. */
    CHECK(build_tlas_sidecar_table(nullptr, 0u, 2u, 64u, false, {0ull, 0ull}, table, any),
          "all-zero BLAS sidecars succeeds cleanly");
    CHECK(!any && table.empty(), "all-zero BLAS sidecars produces no RTTS table");

    /* Zero instances -> succeeds with out_any_sidecar=false. */
    CHECK(build_tlas_sidecar_table(nullptr, 0u, 0u, 64u, false, {0x1000ull}, table, any),
          "zero instances succeeds cleanly");
    CHECK(!any && table.empty(), "zero instances produces no RTTS table");

    /* Truncated / null instance buffer with active BLAS sidecar -> fails closed. */
    std::vector<uint8_t> short_buf(63u, 0u);
    CHECK(!build_tlas_sidecar_table(nullptr, 64u, 1u, 64u, false, {0x1000ull}, table, any),
          "null instance bytes rejected");
    CHECK(!build_tlas_sidecar_table(short_buf.data(), short_buf.size(), 1u, 64u, false, {0x1000ull}, table, any),
          "truncated instance buffer rejected");
    CHECK(!build_tlas_sidecar_table(short_buf.data(), 64u, 1u, 64u, true, {0x1000ull}, table, any),
          "user_id stride < 68 rejected");

    /* 3 instances (stride 68 with user_id): blas_idx = 0 (no sc), 2 (sc B), 99 (OOB -> 0), plus 1 (sc A). */
    const uint32_t stride = 68u;
    std::vector<uint8_t> inst_buf(3u * stride, 0u);
    const uint32_t idxs[3] = {0u, 2u, 99u};
    for (uint32_t i = 0u; i < 3u; ++i) {
        std::memcpy(inst_buf.data() + static_cast<size_t>(i) * stride + 60u, &idxs[i], sizeof(uint32_t));
    }
    const std::vector<uint64_t> blas_vas = {0ull, 0x1122334455667788ull, 0xAABBCCDDEEFF0011ull};
    CHECK(build_tlas_sidecar_table(inst_buf.data(), inst_buf.size(), 3u, stride, true, blas_vas, table, any),
          "mixed RTTS table builds");
    CHECK(any && table.size() == 16u + 3u * sizeof(uint64_t), "RTTS table byte size");

    NativeRtTlasSidecarTableHeader hdr{};
    std::memcpy(&hdr, table.data(), sizeof(hdr));
    CHECK(hdr.magic == kRtTlasSidecarTableMagic && hdr.magic == 0x53545452u, "RTTS magic");
    CHECK(hdr.instance_count == 3u, "RTTS instance_count");
    CHECK(hdr.reserved == 0ull, "RTTS reserved zero");

    uint64_t got[3] = {};
    std::memcpy(got, table.data() + sizeof(hdr), sizeof(got));
    CHECK(got[0] == 0ull && got[1] == 0xAABBCCDDEEFF0011ull && got[2] == 0ull,
          "RTTS per-instance BLAS sidecar VAs");

    ++g_pass;
}

static void test_sidecar_refit_meta_validation() {
    std::string err;

    /* Plain single-geometry triangle BLAS refit (no sidecar). */
    NativeRtMultiGeomSidecarLayout empty_layout{};
    CHECK(validate_sidecar_refit_meta({0u}, empty_layout, {{0u, 0u, 0ull}}, err),
          "plain BLAS refit meta passes");
    CHECK(!validate_sidecar_refit_meta({0u}, empty_layout, {{0u, 1u, 128ull}}, err),
          "curve refit onto plain BLAS rejected");
    CHECK(!validate_sidecar_refit_meta({0u, 0u}, empty_layout, {{0u, 0u, 0ull}}, err),
          "geometry count mismatch rejected");

    /* Multi-geometry RTDT BLAS: geom 0 = curve, geom 1 = plain AABB, geom 2 = motion triangle. */
    NativeRtMultiGeomSidecarLayout rtdt{};
    CHECK(plan_rt_multi_geom_sidecar_layout(
              {{0u, 320ull, true}, {1u, 0ull, false}, {2u, 512ull, true}}, rtdt, err),
          "plan RTDT sidecar layout");
    const std::vector<uint8_t> kinds = {1u, 0u, 2u};
    CHECK(validate_sidecar_refit_meta(
              kinds, rtdt, {{0u, 1u, 320ull}, {1u, 0u, 0ull}, {2u, 2u, 256ull}}, err),
          "matching RTDT refit meta passes (including smaller payload)");
    CHECK(!validate_sidecar_refit_meta(
              kinds, rtdt, {{0u, 1u, 321ull}, {1u, 0u, 0ull}, {2u, 2u, 256ull}}, err),
          "oversized curve payload rejected");
    CHECK(!validate_sidecar_refit_meta(
              kinds, rtdt, {{0u, 1u, 320ull}, {1u, 0u, 0ull}, {2u, 3u, 256ull}}, err),
          "motion tri vs motion aabb kind mismatch rejected");
    CHECK(!validate_sidecar_refit_meta(
              kinds, rtdt, {{0u, 0u, 0ull}, {1u, 0u, 0ull}, {2u, 2u, 256ull}}, err),
          "plain geometry replacing sidecar geometry rejected");

    ++g_pass;
}

int main() {
    test_gates_and_sidecar_slot();
    test_sidecar_header_layouts();
    test_expand_pcs_and_fail_closed_validation();
    test_tlas_sidecar_table_rtts();
    test_sidecar_refit_meta_validation();
    std::printf("test_native_m3_rt_cm: pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
