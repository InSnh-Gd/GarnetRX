/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_rt_cm_pure.h - Pure C++17 gates, sidecar header layouts
 * ('RTCV', 'RTMG', 'RTMT'), expand-pass push-constant packers (64B/64B/88B),
 * and fail-closed validation for pure-native RT curves and motion blur.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_RT_CM_PURE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_RT_CM_PURE_H

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace gm::native::rt {

/* Dedicated Stage Table slot for RT curve/motion sidecar BDA (matches NMA rt_sidecar_slot < 31). */
inline constexpr uint32_t kNativeRtSidecarSlot = 30u;

/* Sidecar magics and strides matching garnet_rt_curves.h, garnet_rt_motion.h, and NMA rt_cm ABI. */
inline constexpr uint32_t kRtCurveMetaMagic      = 0x52544356u; /* 'RTCV' */
inline constexpr uint32_t kRtMotionGeomMagic     = 0x52544D47u; /* 'RTMG' */
inline constexpr uint32_t kRtMotionTlasMagic     = 0x52544D54u; /* 'RTMT' */
inline constexpr uint32_t kRtTlasSidecarTableMagic = 0x53545452u; /* 'RTTS' little-endian */
inline constexpr uint32_t kRtSidecarDirMagic     = 0x54445452u; /* 'RTDT' little-endian */
inline constexpr uint32_t kRtSidecarDirVersion   = 1u;
inline constexpr uint64_t kRtSidecarSubAlign     = 64ull;
inline constexpr uint64_t kRtSidecarHeaderBytes  = 64ull;

inline constexpr uint32_t kRtCurveTypeRound      = 0u;
inline constexpr uint32_t kRtCurveTypeFlat       = 1u;

inline constexpr uint32_t kRtCurveBasisBSpline    = 0u;
inline constexpr uint32_t kRtCurveBasisCatmullRom = 1u;
inline constexpr uint32_t kRtCurveBasisLinear     = 2u;
inline constexpr uint32_t kRtCurveBasisBezier     = 3u;

inline constexpr uint32_t kRtCurveEndCapsNone    = 0u;
inline constexpr uint32_t kRtCurveEndCapsDisk    = 1u;
inline constexpr uint32_t kRtCurveEndCapsSphere  = 2u;

inline constexpr uint32_t kRtCurveCpFmtFloat2    = 0u;
inline constexpr uint32_t kRtCurveCpFmtFloat3    = 1u;
inline constexpr uint32_t kRtCurveCpFmtFloat4    = 2u;
inline constexpr uint32_t kRtCurveCpFmtHalf2     = 3u;
inline constexpr uint32_t kRtCurveCpFmtHalf3     = 4u;
inline constexpr uint32_t kRtCurveCpFmtHalf4     = 5u;
inline constexpr uint32_t kRtCurveCpFmtMax       = 5u;

inline constexpr uint32_t kRtCurveRadFmtFloat    = 0u;
inline constexpr uint32_t kRtCurveRadFmtHalf     = 1u;
inline constexpr uint32_t kRtCurveRadFmtMax      = 1u;

inline constexpr uint32_t kRtVfmtFloat3          = 0u;
inline constexpr uint32_t kRtVfmtFloat2          = 1u;
inline constexpr uint32_t kRtVfmtHalf2           = 2u;
inline constexpr uint32_t kRtVfmtHalf4           = 3u;
inline constexpr uint32_t kRtVfmtShort2Norm      = 4u;
inline constexpr uint32_t kRtVfmtShort4Norm      = 5u;
inline constexpr uint32_t kRtVfmtUShort2Norm     = 6u;
inline constexpr uint32_t kRtVfmtUShort4Norm     = 7u;
inline constexpr uint32_t kRtVfmtMax             = 7u;

inline constexpr uint32_t kRtIdxTypeNone         = 0u;
inline constexpr uint32_t kRtIdxTypeU16          = 1u;
inline constexpr uint32_t kRtIdxTypeU32          = 2u;
inline constexpr uint32_t kRtIdxTypeMax          = 2u;

inline constexpr uint32_t kRtMotionGeomTriangles = 0u;
inline constexpr uint32_t kRtMotionGeomAabbs     = 1u;
inline constexpr uint32_t kRtMotionGeomCurves    = 2u;

inline constexpr uint32_t kRtMotionTriStride     = 36u;
inline constexpr uint32_t kRtMotionAabbStride    = 24u;

inline constexpr uint32_t kRtMotionBorderClamp   = 0u;
inline constexpr uint32_t kRtMotionBorderVanish  = 1u;

inline constexpr uint32_t kRtMotionFlagKfStride16 = (1u << 13u);

/* ---- Default-ON Capability Gates (explicit "0" kill-switch; WindowServer Always False) ---- */

inline bool native_rt_curves_enabled(const char *env_val) {
    return !(env_val != nullptr && env_val[0] == '0' && env_val[1] == '\0');
}

inline bool native_rt_curves_ready(bool is_window_server,
                                   const char *env_val,
                                   bool rt_ready) {
    if (is_window_server || !rt_ready) {
        return false;
    }
    return native_rt_curves_enabled(env_val);
}

inline bool native_rt_motion_enabled(const char *env_val) {
    return !(env_val != nullptr && env_val[0] == '0' && env_val[1] == '\0');
}

inline bool native_rt_motion_ready(bool is_window_server,
                                   const char *env_val,
                                   bool rt_ready) {
    if (is_window_server || !rt_ready) {
        return false;
    }
    return native_rt_motion_enabled(env_val);
}

/* ---- Sidecar Headers & GPU Segment Structs (Byte-Identical to Legacy/NMA) ---- */

struct NativeRtCurveMetaHeader {
    uint32_t magic;
    uint32_t curve_type;
    uint32_t curve_basis;
    uint32_t curve_end_caps;
    uint32_t segment_cp_count;
    uint32_t segment_count;
    uint32_t sub_splits;
    uint32_t flags;
    uint64_t seg_table_off;
    uint64_t sub_map_off;
};

struct NativeRtCurveSegGpu {
    float    b[4][4];
    float    t0;
    float    t1;
    uint32_t segment_id;
    uint32_t geom_index;
};

struct NativeRtMotionGeomHeader {
    uint32_t magic;
    uint32_t geom_kind;
    uint32_t keyframe_count;
    uint32_t prim_count;
    uint32_t start_border;
    uint32_t end_border;
    float    start_time;
    float    end_time;
    uint64_t data_off;
    uint32_t prim_stride;
    uint32_t flags;
};

struct NativeRtMotionTlasHeader {
    uint32_t magic;
    uint32_t instance_count;
    uint32_t xform_type;
    uint32_t xform_count;
    uint64_t inst_meta_off;
    uint64_t xform_data_off;
};

/* Per-instance TLAS sidecar indirection table ('RTTS') bound at Stage Table slot 30.
 * Layout: 16-byte header followed by instance_count uint64_t BLAS sidecar VAs (0 if none). */
struct NativeRtTlasSidecarTableHeader {
    uint32_t magic;
    uint32_t instance_count;
    uint64_t reserved;
};
static_assert(sizeof(NativeRtTlasSidecarTableHeader) == 16u, "RTTS header size");

inline bool build_tlas_sidecar_table(const uint8_t *inst_bytes,
                                     size_t inst_bytes_len,
                                     uint32_t instance_count,
                                     uint32_t stride_bytes,
                                     bool has_user_id,
                                     const std::vector<uint64_t> &blas_sidecar_vas,
                                     std::vector<uint8_t> &out_table,
                                     bool &out_any_sidecar) {
    out_table.clear();
    out_any_sidecar = false;
    bool any_blas_sidecar = false;
    for (uint64_t va : blas_sidecar_vas) {
        if (va != 0ull) {
            any_blas_sidecar = true;
            break;
        }
    }
    if (!any_blas_sidecar || instance_count == 0u) {
        return true;
    }
    const uint32_t min_stride = has_user_id ? 68u : 64u;
    if (!inst_bytes || stride_bytes < min_stride) {
        return false;
    }
    const uint64_t needed =
        static_cast<uint64_t>(instance_count - 1u) * static_cast<uint64_t>(stride_bytes) + min_stride;
    if (needed > static_cast<uint64_t>(inst_bytes_len)) {
        return false;
    }
    const size_t total_bytes = sizeof(NativeRtTlasSidecarTableHeader) +
                               static_cast<size_t>(instance_count) * sizeof(uint64_t);
    out_table.assign(total_bytes, 0u);
    for (uint32_t i = 0u; i < instance_count; ++i) {
        const uint8_t *p = inst_bytes + static_cast<size_t>(i) * stride_bytes;
        uint32_t blas_idx = 0u;
        std::memcpy(&blas_idx, p + 60u, sizeof(uint32_t));
        const uint64_t sc_va = (blas_idx < blas_sidecar_vas.size()) ? blas_sidecar_vas[blas_idx] : 0ull;
        if (sc_va != 0ull) {
            out_any_sidecar = true;
        }
        std::memcpy(out_table.data() + sizeof(NativeRtTlasSidecarTableHeader) +
                        static_cast<size_t>(i) * sizeof(uint64_t),
                    &sc_va, sizeof(uint64_t));
    }
    if (!out_any_sidecar) {
        out_table.clear();
        return true;
    }
    NativeRtTlasSidecarTableHeader hdr{kRtTlasSidecarTableMagic, instance_count, 0ull};
    std::memcpy(out_table.data(), &hdr, sizeof(hdr));
    return true;
}

struct NativeRtMotionTlasInst {
    uint64_t blas_bda;
    uint32_t xform_start;
    uint32_t xform_count;
    uint32_t start_border;
    uint32_t end_border;
    float    start_time;
    float    end_time;
    uint32_t options;
    uint32_t ift_offset;
    uint32_t user_id;
    uint32_t mask;
    uint32_t _pad0;
    uint32_t _pad1;
    uint32_t _pad2;
};

/* ---- Expand-Pass Push-Constant Structs (Matches garnet_rt_spv_abi.h) ---- */

struct NativeRtCurveExpandPc {
    uint64_t cp_addr;
    uint64_t rad_addr;
    uint64_t idx_addr;
    uint64_t aabb_dst_addr;
    uint64_t seg_dst_addr;
    uint32_t segment_count;
    uint32_t control_point_count;
    uint32_t cp_stride;
    uint32_t rad_stride;
    uint32_t geom_index;
    uint32_t packed_flags;
};

struct NativeRtMotionBlasExpandPc {
    uint64_t kf_addrs_bda;
    uint64_t idx_addr;
    uint64_t xform_addr;
    uint64_t aabb_dst_addr;
    uint64_t payload_dst_addr;
    uint64_t blas_aabb_addr;
    uint32_t prim_count;
    uint32_t keyframe_count;
    uint32_t src_stride;
    uint32_t packed_flags;
};

struct NativeRtMotionTlasExpandPc {
    uint64_t inst_src_addr;
    uint64_t xform_src_addr;
    uint64_t blas_table_addr;
    uint64_t count_addr;
    uint64_t vk_inst_dst_addr;
    uint64_t inst_meta_dst_addr;
    uint64_t unit_box_blas_bda;
    uint32_t max_count;
    uint32_t src_stride;
    uint32_t blas_count;
    uint32_t xform_count;
    uint32_t packed_flags;
    uint32_t _pad;
    uint64_t xform_count_addr;
};

static_assert(sizeof(NativeRtCurveMetaHeader) == 48u, "RTCV header size");
static_assert(sizeof(NativeRtCurveSegGpu) == 80u, "curve seg size");
static_assert(sizeof(NativeRtMotionGeomHeader) == 48u, "RTMG header size");
static_assert(sizeof(NativeRtMotionTlasHeader) == 32u, "RTMT header size");
static_assert(sizeof(NativeRtMotionTlasInst) == 64u, "motion TLAS inst size");
static_assert(sizeof(NativeRtCurveExpandPc) == 64u, "CurvesExpand PC size");
static_assert(sizeof(NativeRtMotionBlasExpandPc) == 64u, "MotionBlasExpand PC size");
static_assert(sizeof(NativeRtMotionTlasExpandPc) == 88u, "MotionTlasExpand PC size");

/* ---- Curve Helpers & Validation ---- */

struct NativeRtCurveGeomInput {
    uint32_t curve_type          = 0u;
    uint32_t curve_basis         = 0u;
    uint32_t end_caps            = 0u;
    uint32_t segment_cp_count    = 0u;
    uint32_t segment_count       = 0u;
    uint32_t control_point_count = 0u;
    uint32_t cp_stride           = 0u;
    uint32_t rad_stride          = 0u;
    uint32_t cp_fmt              = 0u;
    uint32_t rad_fmt             = 0u;
    uint32_t idx_type            = 0u;
    uint32_t geom_index          = 0u;
};

inline uint32_t curve_sub_splits(uint32_t curve_basis) {
    return (curve_basis == kRtCurveBasisLinear) ? 1u : 2u;
}

inline bool validate_curve_geom_input(const NativeRtCurveGeomInput &in, std::string &out_error) {
    if (in.curve_type != kRtCurveTypeRound && in.curve_type != kRtCurveTypeFlat) {
        out_error = "invalid curve type";
        return false;
    }
    if (in.curve_basis > kRtCurveBasisBezier) {
        out_error = "invalid curve basis";
        return false;
    }
    if (in.end_caps > kRtCurveEndCapsSphere) {
        out_error = "invalid curve end caps";
        return false;
    }
    const bool valid_cp_cnt =
        (in.curve_basis == kRtCurveBasisLinear) ? (in.segment_cp_count == 2u) :
        (in.curve_basis == kRtCurveBasisCatmullRom) ? (in.segment_cp_count == 4u) :
        (in.segment_cp_count == 3u || in.segment_cp_count == 4u);
    if (!valid_cp_cnt) {
        out_error = "invalid segmentControlPointCount for curve basis";
        return false;
    }
    if (in.segment_count == 0u || in.control_point_count == 0u) {
        out_error = "curve segment_count and control_point_count must be non-zero";
        return false;
    }
    if (in.cp_stride == 0u || in.rad_stride == 0u) {
        out_error = "curve cp_stride and rad_stride must be non-zero";
        return false;
    }
    const uint32_t splits = curve_sub_splits(in.curve_basis);
    if (in.segment_count > std::numeric_limits<uint32_t>::max() / splits) {
        out_error = "curve AABB count overflow";
        return false;
    }
    if (in.cp_fmt > kRtCurveCpFmtMax) {
        out_error = "invalid curve control point format code";
        return false;
    }
    if (in.rad_fmt > kRtCurveRadFmtMax) {
        out_error = "invalid curve radius format code";
        return false;
    }
    if (in.idx_type > kRtIdxTypeMax) {
        out_error = "invalid curve index type code";
        return false;
    }
    return true;
}

inline bool pack_curve_meta_header(const NativeRtCurveGeomInput &in,
                                   uint64_t seg_table_off,
                                   uint64_t sub_map_off,
                                   NativeRtCurveMetaHeader &out,
                                   std::string &out_error) {
    out = {};
    if (!validate_curve_geom_input(in, out_error)) {
        return false;
    }
    if (seg_table_off < sizeof(NativeRtCurveMetaHeader)) {
        out_error = "curve seg_table_off overlaps RTCV header";
        return false;
    }
    out.magic = kRtCurveMetaMagic;
    out.curve_type = in.curve_type;
    out.curve_basis = in.curve_basis;
    out.curve_end_caps = in.end_caps;
    out.segment_cp_count = in.segment_cp_count;
    out.segment_count = in.segment_count;
    out.sub_splits = curve_sub_splits(in.curve_basis);
    out.flags = 0u;
    out.seg_table_off = seg_table_off;
    out.sub_map_off = sub_map_off;
    return true;
}

inline bool pack_curve_expand_pc(const NativeRtCurveGeomInput &in,
                                 uint64_t cp_addr,
                                 uint64_t rad_addr,
                                 uint64_t idx_addr,
                                 uint64_t aabb_dst_addr,
                                 uint64_t seg_dst_addr,
                                 NativeRtCurveExpandPc &out,
                                 std::string &out_error) {
    out = {};
    if (!validate_curve_geom_input(in, out_error)) {
        return false;
    }
    if (cp_addr == 0ull || rad_addr == 0ull || aabb_dst_addr == 0ull || seg_dst_addr == 0ull) {
        out_error = "CurvesExpand requires non-zero control point, radius, AABB, and segment VAs";
        return false;
    }
    const uint32_t splits = curve_sub_splits(in.curve_basis);
    out.cp_addr = cp_addr;
    out.rad_addr = rad_addr;
    out.idx_addr = idx_addr;
    out.aabb_dst_addr = aabb_dst_addr;
    out.seg_dst_addr = seg_dst_addr;
    out.segment_count = in.segment_count;
    out.control_point_count = in.control_point_count;
    out.cp_stride = in.cp_stride;
    out.rad_stride = in.rad_stride;
    out.geom_index = in.geom_index;
    out.packed_flags = (in.cp_fmt & 0xFu) |
                       ((in.rad_fmt & 0xFu) << 4u) |
                       ((in.idx_type & 0xFu) << 8u) |
                       ((in.curve_basis & 0xFu) << 12u) |
                       ((in.segment_cp_count & 0xFu) << 16u) |
                       ((splits & 0xFu) << 20u);
    return true;
}

/* ---- Motion BLAS & TLAS Helpers & Validation ---- */

struct NativeRtMotionGeomInput {
    uint32_t geom_kind       = 0u;
    uint32_t keyframe_count  = 0u;
    uint32_t prim_count      = 0u;
    uint32_t start_border    = 0u;
    uint32_t end_border      = 0u;
    float    start_time      = 0.0f;
    float    end_time        = 1.0f;
    uint32_t src_stride      = 0u;
    uint32_t vfmt            = 0u;
    uint32_t idx_type        = 0u;
    bool     xform_row_major = false;
    bool     kf_stride16     = false;
};

inline bool validate_motion_geom_input(const NativeRtMotionGeomInput &in, std::string &out_error) {
    if (in.geom_kind == kRtMotionGeomCurves) {
        out_error = "UNSUPPORTED: combined motion-curve geometry is not yet supported";
        return false;
    }
    if (in.geom_kind != kRtMotionGeomTriangles && in.geom_kind != kRtMotionGeomAabbs) {
        out_error = "invalid motion geometry kind";
        return false;
    }
    if (in.keyframe_count < 2u || in.prim_count == 0u) {
        out_error = "motion geometry requires keyframe_count >= 2 and prim_count > 0";
        return false;
    }
    if (in.start_border > kRtMotionBorderVanish || in.end_border > kRtMotionBorderVanish) {
        out_error = "invalid motion border mode";
        return false;
    }
    if (!std::isfinite(in.start_time) || !std::isfinite(in.end_time) ||
        in.start_time > in.end_time) {
        out_error = "invalid motion time interval";
        return false;
    }
    if (in.src_stride == 0u) {
        out_error = "motion src_stride must be non-zero";
        return false;
    }
    if (in.vfmt > kRtVfmtMax) {
        out_error = "invalid motion vertex format code";
        return false;
    }
    if (in.idx_type > kRtIdxTypeMax) {
        out_error = "invalid motion index type code";
        return false;
    }
    return true;
}

inline bool pack_motion_geom_header(const NativeRtMotionGeomInput &in,
                                    uint64_t data_off,
                                    NativeRtMotionGeomHeader &out,
                                    std::string &out_error) {
    out = {};
    if (!validate_motion_geom_input(in, out_error)) {
        return false;
    }
    if (data_off < sizeof(NativeRtMotionGeomHeader)) {
        out_error = "motion data_off overlaps RTMG header";
        return false;
    }
    out.magic = kRtMotionGeomMagic;
    out.geom_kind = in.geom_kind;
    out.keyframe_count = in.keyframe_count;
    out.prim_count = in.prim_count;
    out.start_border = in.start_border;
    out.end_border = in.end_border;
    out.start_time = in.start_time;
    out.end_time = in.end_time;
    out.data_off = data_off;
    out.prim_stride = (in.geom_kind == kRtMotionGeomTriangles) ? kRtMotionTriStride
                                                               : kRtMotionAabbStride;
    out.flags = 0u;
    return true;
}

inline bool pack_motion_blas_expand_pc(const NativeRtMotionGeomInput &in,
                                       uint64_t kf_addrs_bda,
                                       uint64_t idx_addr,
                                       uint64_t xform_addr,
                                       uint64_t aabb_dst_addr,
                                       uint64_t payload_dst_addr,
                                       uint64_t blas_aabb_addr,
                                       NativeRtMotionBlasExpandPc &out,
                                       std::string &out_error) {
    out = {};
    if (!validate_motion_geom_input(in, out_error)) {
        return false;
    }
    if (kf_addrs_bda == 0ull || aabb_dst_addr == 0ull || payload_dst_addr == 0ull) {
        out_error = "MotionBlasExpand requires non-zero kf_addrs, AABB, and payload VAs";
        return false;
    }
    out.kf_addrs_bda = kf_addrs_bda;
    out.idx_addr = idx_addr;
    out.xform_addr = xform_addr;
    out.aabb_dst_addr = aabb_dst_addr;
    out.payload_dst_addr = payload_dst_addr;
    out.blas_aabb_addr = blas_aabb_addr;
    out.prim_count = in.prim_count;
    out.keyframe_count = in.keyframe_count;
    out.src_stride = in.src_stride;
    out.packed_flags = (in.vfmt & 0xFu) |
                       ((in.idx_type & 0xFu) << 4u) |
                       ((in.geom_kind & 0xFu) << 8u) |
                       (in.xform_row_major ? (1u << 12u) : 0u) |
                       (in.kf_stride16 ? kRtMotionFlagKfStride16 : 0u);
    return true;
}

inline bool pack_motion_tlas_header(uint32_t instance_count,
                                    uint32_t xform_type,
                                    uint32_t xform_count,
                                    uint64_t inst_meta_off,
                                    uint64_t xform_data_off,
                                    NativeRtMotionTlasHeader &out,
                                    std::string &out_error) {
    out = {};
    if (instance_count == 0u || xform_type > 1u ||
        inst_meta_off < sizeof(NativeRtMotionTlasHeader) ||
        xform_data_off < inst_meta_off) {
        out_error = "invalid RTMT header parameters";
        return false;
    }
    out.magic = kRtMotionTlasMagic;
    out.instance_count = instance_count;
    out.xform_type = xform_type;
    out.xform_count = xform_count;
    out.inst_meta_off = inst_meta_off;
    out.xform_data_off = xform_data_off;
    return true;
}

inline bool pack_motion_tlas_expand_pc(uint64_t inst_src_addr,
                                       uint64_t xform_src_addr,
                                       uint64_t blas_table_addr,
                                       uint64_t count_addr,
                                       uint64_t vk_inst_dst_addr,
                                       uint64_t inst_meta_dst_addr,
                                       uint64_t unit_box_blas_bda,
                                       uint64_t xform_count_addr,
                                       uint32_t max_count,
                                       uint32_t src_stride,
                                       uint32_t blas_count,
                                       uint32_t xform_count,
                                       uint32_t packed_flags,
                                       NativeRtMotionTlasExpandPc &out,
                                       std::string &out_error) {
    out = {};
    if (inst_src_addr == 0ull || blas_table_addr == 0ull ||
        vk_inst_dst_addr == 0ull || inst_meta_dst_addr == 0ull ||
        unit_box_blas_bda == 0ull) {
        out_error = "MotionTlasExpand requires non-zero source, table, output, and unit_box VAs";
        return false;
    }
    if (max_count == 0u || src_stride == 0u || blas_count == 0u) {
        out_error = "MotionTlasExpand requires non-zero max_count, src_stride, and blas_count";
        return false;
    }
    out.inst_src_addr = inst_src_addr;
    out.xform_src_addr = xform_src_addr;
    out.blas_table_addr = blas_table_addr;
    out.count_addr = count_addr;
    out.vk_inst_dst_addr = vk_inst_dst_addr;
    out.inst_meta_dst_addr = inst_meta_dst_addr;
    out.unit_box_blas_bda = unit_box_blas_bda;
    out.max_count = max_count;
    out.src_stride = src_stride;
    out.blas_count = blas_count;
    out.xform_count = xform_count;
    out.packed_flags = packed_flags;
    out._pad = 0u;
    out.xform_count_addr = xform_count_addr;
    return true;
}

/* ---- Multi-Geometry 'RTDT' v1 Sidecar Directory Table ---- */

struct NativeRtSidecarDirHeader {
    uint32_t magic;      /* kRtSidecarDirMagic ('RTDT') */
    uint32_t version;    /* kRtSidecarDirVersion (1u) */
    uint32_t geom_count;
    uint32_t reserved;
};
static_assert(sizeof(NativeRtSidecarDirHeader) == 16u, "RTDT directory header size");

struct NativeRtMultiGeomSidecarEntry {
    uint32_t geom_index = 0u;
    uint64_t payload_bytes = 0ull;
    bool     has_sidecar = false;
};

struct NativeRtMultiGeomSidecarSlot {
    uint64_t sub_offset = 0ull;      /* 0 for inactive (triangle/aabb) geometries */
    uint64_t header_bytes = 0ull;    /* kRtSidecarHeaderBytes (64B) when active */
    uint64_t payload_offset = 0ull;  /* sub_offset + header_bytes when active */
    uint64_t payload_bytes = 0ull;
    bool     active = false;
};

struct NativeRtMultiGeomSidecarLayout {
    bool     use_directory = false;   /* false for single-geom backward compat */
    uint32_t geom_count = 0u;
    uint64_t dir_table_bytes = 0ull;  /* align_up(16 + geom_count * 8, 64) when use_directory */
    uint64_t total_bytes = 0ull;      /* 64B-aligned total sidecar buffer size */
    std::vector<NativeRtMultiGeomSidecarSlot> slots;
};

inline bool rt_sidecar_checked_add(uint64_t a, uint64_t b, uint64_t &out) {
    if (b > std::numeric_limits<uint64_t>::max() - a) {
        return false;
    }
    out = a + b;
    return true;
}

inline bool rt_sidecar_checked_align_up(uint64_t v, uint64_t align, uint64_t &out) {
    if (align == 0ull || (align & (align - 1ull)) != 0ull) {
        return false;
    }
    uint64_t tmp = 0ull;
    if (!rt_sidecar_checked_add(v, align - 1ull, tmp)) {
        return false;
    }
    out = tmp & ~(align - 1ull);
    return true;
}

inline bool plan_rt_multi_geom_sidecar_layout(
    const std::vector<NativeRtMultiGeomSidecarEntry> &entries,
    NativeRtMultiGeomSidecarLayout &out,
    std::string &out_error) {
    out = {};
    if (entries.empty()) {
        return true;
    }
    if (entries.size() > static_cast<size_t>(std::numeric_limits<uint32_t>::max())) {
        out_error = "sidecar geometry count exceeds uint32_t";
        return false;
    }
    const uint32_t geom_count = static_cast<uint32_t>(entries.size());
    uint32_t active_count = 0u;
    for (uint32_t i = 0u; i < geom_count; ++i) {
        if (entries[i].geom_index != i) {
            out_error = "sidecar geometry entries must be densely indexed 0..geom_count-1";
            return false;
        }
        if (entries[i].has_sidecar) {
            ++active_count;
        }
    }
    out.geom_count = geom_count;
    out.slots.assign(geom_count, NativeRtMultiGeomSidecarSlot{});
    if (active_count == 0u) {
        return true;
    }

    uint64_t cursor = 0ull;
    if (geom_count > 1u) {
        out.use_directory = true;
        if (static_cast<uint64_t>(geom_count) >
            (std::numeric_limits<uint64_t>::max() - sizeof(NativeRtSidecarDirHeader)) / sizeof(uint64_t)) {
            out_error = "RTDT directory table size overflow";
            return false;
        }
        const uint64_t raw_dir =
            sizeof(NativeRtSidecarDirHeader) + static_cast<uint64_t>(geom_count) * sizeof(uint64_t);
        if (!rt_sidecar_checked_align_up(raw_dir, kRtSidecarSubAlign, out.dir_table_bytes)) {
            out_error = "RTDT directory alignment overflow";
            return false;
        }
        cursor = out.dir_table_bytes;
    }

    for (uint32_t i = 0u; i < geom_count; ++i) {
        if (!entries[i].has_sidecar) {
            continue;
        }
        uint64_t sub_off = 0ull;
        uint64_t payload_off = 0ull;
        uint64_t sub_end = 0ull;
        uint64_t next_cursor = 0ull;
        if (!rt_sidecar_checked_align_up(cursor, kRtSidecarSubAlign, sub_off) ||
            !rt_sidecar_checked_add(sub_off, kRtSidecarHeaderBytes, payload_off) ||
            !rt_sidecar_checked_add(payload_off, entries[i].payload_bytes, sub_end) ||
            !rt_sidecar_checked_align_up(sub_end, kRtSidecarSubAlign, next_cursor)) {
            out_error = "RTDT sidecar sub-block size overflow";
            return false;
        }
        auto &slot = out.slots[i];
        slot.active = true;
        slot.sub_offset = sub_off;
        slot.header_bytes = kRtSidecarHeaderBytes;
        slot.payload_offset = payload_off;
        slot.payload_bytes = entries[i].payload_bytes;
        cursor = next_cursor;
    }
    out.total_bytes = cursor;
    return true;
}

inline bool pack_rt_sidecar_dir_header_and_table(
    uint8_t *dst,
    size_t dst_len,
    const NativeRtMultiGeomSidecarLayout &layout,
    std::string &out_error) {
    if (!dst || !layout.use_directory || layout.geom_count == 0u ||
        layout.slots.size() != layout.geom_count) {
        out_error = "invalid RTDT directory destination or layout";
        return false;
    }
    const uint64_t min_bytes =
        sizeof(NativeRtSidecarDirHeader) + static_cast<uint64_t>(layout.geom_count) * sizeof(uint64_t);
    if (layout.dir_table_bytes < min_bytes || static_cast<uint64_t>(dst_len) < layout.dir_table_bytes) {
        out_error = "RTDT directory buffer too small";
        return false;
    }
    std::memset(dst, 0, static_cast<size_t>(layout.dir_table_bytes));
    NativeRtSidecarDirHeader hdr{};
    hdr.magic = kRtSidecarDirMagic;
    hdr.version = kRtSidecarDirVersion;
    hdr.geom_count = layout.geom_count;
    hdr.reserved = 0u;
    std::memcpy(dst, &hdr, sizeof(hdr));
    auto *table = dst + sizeof(NativeRtSidecarDirHeader);
    for (uint32_t i = 0u; i < layout.geom_count; ++i) {
        const uint64_t rel_off = layout.slots[i].active ? layout.slots[i].sub_offset : 0ull;
        std::memcpy(table + static_cast<size_t>(i) * sizeof(uint64_t), &rel_off, sizeof(rel_off));
    }
    return true;
}

struct NativeRtSidecarRefitExpectation {
    uint32_t geom_index    = 0u;
    uint8_t  sidecar_kind  = 0u; /* 0=none, 1=curve, 2=motion_tri, 3=motion_aabb */
    uint64_t payload_bytes = 0ull;
};

/* Validate refit geometry sidecar kinds and slot capacities against the source BLAS metadata.
 * Shared between encode-time (!srcPending) and execute-time (srcPending) refit checks. */
inline bool validate_sidecar_refit_meta(
    const std::vector<uint8_t> &src_sidecar_kinds,
    const NativeRtMultiGeomSidecarLayout &src_layout,
    const std::vector<NativeRtSidecarRefitExpectation> &reqs,
    std::string &out_error) {
    if (src_sidecar_kinds.size() != reqs.size()) {
        out_error = "refitAccelerationStructure: source BLAS sidecar geometry count mismatch";
        return false;
    }
    for (size_t i = 0u; i < reqs.size(); ++i) {
        const auto &req = reqs[i];
        const uint8_t expected_kind = src_sidecar_kinds[i];
        if (req.sidecar_kind != expected_kind) {
            if (req.sidecar_kind == 1u) {
                out_error = "refitAccelerationStructure: geometry descriptor kind mismatch (expected curve)";
            } else if (req.sidecar_kind == 2u || req.sidecar_kind == 3u) {
                out_error = "refitAccelerationStructure: geometry descriptor kind mismatch (expected motion)";
            } else {
                out_error = "refitAccelerationStructure: geometry descriptor kind mismatch (expected sidecar geometry)";
            }
            return false;
        }
        if (req.sidecar_kind != 0u) {
            if (req.geom_index >= src_layout.slots.size() ||
                !src_layout.slots[req.geom_index].active ||
                req.payload_bytes > src_layout.slots[req.geom_index].payload_bytes) {
                out_error = (req.sidecar_kind == 1u)
                                ? "refitAccelerationStructure: curve sidecar slot missing or undersized"
                                : "refitAccelerationStructure: motion sidecar slot missing or undersized";
                return false;
            }
        }
    }
    return true;
}

} // namespace gm::native::rt

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_RT_CM_PURE_H */
