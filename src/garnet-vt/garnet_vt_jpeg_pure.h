#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ITU-T T.81 baseline JPEG bitstream parser and VCN 5.0 (JPEG 5.0 / VER_3)
 * decode planner and indirect-buffer builder.
 */

#define GARNET_VT_JPEG_MIN_DIM              16u
#define GARNET_VT_JPEG_MAX_DIM              16384u
#define GARNET_VT_JPEG_MAX_BITSTREAM_BYTES  (64u * 1024u * 1024u)
#define GARNET_VT_JPEG_MAX_OUTPUT_BYTES     (256u * 1024u * 1024u)
#define GARNET_VT_JPEG_PITCH_ALIGN          256u
/* Upload buffers must be mapped (and zeroed) up to the aligned bitstream size. */
#define GARNET_VT_JPEG_BITSTREAM_ALIGN      128u
#define GARNET_VT_JPEG_BITSTREAM_VA_ALIGN   256ull
#define GARNET_VT_JPEG_MAX_IB_DWORDS        128u

/* VCN 5.0 (RDECODE_JPEG_VER_3) JRBC packet encoding and register offsets. */
#define GARNET_JPEG5_PKTJ_COND0             0u
#define GARNET_JPEG5_PKTJ_COND3             3u
#define GARNET_JPEG5_PKTJ_TYPE0             0u
#define GARNET_JPEG5_PKTJ_TYPE3             3u
#define GARNET_JPEG5_PKTJ(reg, cond, type) \
    (((uint32_t)(reg) & 0x3FFFFu) | (((uint32_t)(cond) & 0xFu) << 24) | (((uint32_t)(type) & 0xFu) << 28))

#define GARNET_JPEG5_REG_CNTL               0x4000u
#define GARNET_JPEG5_REG_RB_BASE            0x4001u
#define GARNET_JPEG5_REG_RB_WPTR            0x4002u
#define GARNET_JPEG5_REG_RB_RPTR            0x4003u
#define GARNET_JPEG5_REG_RB_SIZE            0x4004u
#define GARNET_JPEG5_REG_INT_EN             0x400au
#define GARNET_JPEG5_REG_INT_STAT           0x400bu
#define GARNET_JPEG5_REG_TIER_CNTL2_1       0x400eu
#define GARNET_JPEG5_REG_FC_VUP_COEF_CNTL0  0x4010u
#define GARNET_JPEG5_REG_FC_VUP_COEF_CNTL1  0x4011u
#define GARNET_JPEG5_REG_FC_VUP_COEF_CNTL2  0x4012u
#define GARNET_JPEG5_REG_FC_VUP_COEF_CNTL3  0x4013u
#define GARNET_JPEG5_REG_FC_HUP_COEF_CNTL0  0x4014u
#define GARNET_JPEG5_REG_FC_HUP_COEF_CNTL1  0x4015u
#define GARNET_JPEG5_REG_FC_HUP_COEF_CNTL2  0x4016u
#define GARNET_JPEG5_REG_FC_HUP_COEF_CNTL3  0x4017u
#define GARNET_JPEG5_REG_FC_R_COEF          0x4018u
#define GARNET_JPEG5_REG_FC_G_COEF          0x4019u
#define GARNET_JPEG5_REG_FC_B_COEF          0x401au
#define GARNET_JPEG5_REG_ROI_CROP_START     0x401bu
#define GARNET_JPEG5_REG_ROI_CROP_STRIDE    0x401cu
#define GARNET_JPEG5_REG_OUTBUF_CNTL_1      0x4040u
#define GARNET_JPEG5_REG_OUTBUF_WPTR_1      0x4041u
#define GARNET_JPEG5_REG_OUTBUF_RPTR_1      0x4042u
#define GARNET_JPEG5_REG_PITCH_1            0x4043u
#define GARNET_JPEG5_REG_UV_PITCH_1         0x4044u
#define GARNET_JPEG5_REG_DEC_Y_TILING_1     0x4048u
#define GARNET_JPEG5_REG_DEC_UV_TILING_1    0x4049u
#define GARNET_JPEG5_REG_DEC_ADDR_MODE_1    0x404bu
#define GARNET_JPEG5_REG_DEC_SOFT_RST_1     0x4051u
#define GARNET_JPEG5_REG_FC_SPS_INFO        0x4052u
#define GARNET_JPEG5_REG_JRBC_COND_RD_TIMER 0x408eu
#define GARNET_JPEG5_REG_JRBC_REF_DATA      0x408fu
#define GARNET_JPEG5_REG_LMI_RD_BAR_LO_1    0x40b2u
#define GARNET_JPEG5_REG_LMI_RD_BAR_HI_1    0x40b3u
#define GARNET_JPEG5_REG_LMI_WR_BAR_LO_1    0x40b4u
#define GARNET_JPEG5_REG_LMI_WR_BAR_HI_1    0x40b5u
#define GARNET_JPEG5_REG_FC_TIMEOUT_CNT     0x4183u
#define GARNET_JPEG5_REG_LUMA_BASE0_0       0x41c0u
#define GARNET_JPEG5_REG_CHROMA_BASE0_0     0x41c1u
#define GARNET_JPEG5_REG_CHROMAV_BASE0_0    0x41c2u

#define GARNET_JPEG5_TILE_LINEAR            0u
#define GARNET_JPEG5_TILE_8X8               1u

/* GFX12 ADDR3 swizzle modes admitted by JPEG 5.0. */
#define GARNET_JPEG5_SWIZZLE_LINEAR         0u
#define GARNET_JPEG5_SWIZZLE_256B_2D        1u
#define GARNET_JPEG5_SWIZZLE_4KB_2D         2u
#define GARNET_JPEG5_SWIZZLE_64KB_2D        3u
#define GARNET_JPEG5_SWIZZLE_256KB_2D       4u

enum garnet_vt_jpeg_status {
    GARNET_VT_JPEG_OK = 0,
    GARNET_VT_JPEG_ERR_INVALID_ARG,
    GARNET_VT_JPEG_ERR_TRUNCATED,
    GARNET_VT_JPEG_ERR_BAD_MARKER,
    GARNET_VT_JPEG_ERR_UNSUPPORTED_SOF,
    GARNET_VT_JPEG_ERR_BAD_DIMENSIONS,
    GARNET_VT_JPEG_ERR_UNSUPPORTED_SUBSAMPLING,
    GARNET_VT_JPEG_ERR_BAD_DQT,
    GARNET_VT_JPEG_ERR_BAD_DHT,
    GARNET_VT_JPEG_ERR_BAD_DRI,
    GARNET_VT_JPEG_ERR_BAD_SOS,
    GARNET_VT_JPEG_ERR_MISSING_TABLE,
    GARNET_VT_JPEG_ERR_BAD_SCAN,
    GARNET_VT_JPEG_ERR_OVERFLOW,
    GARNET_VT_JPEG_ERR_HW_UNAVAILABLE,
};

enum garnet_vt_jpeg_subsampling {
    GARNET_VT_JPEG_SUBSAMPLING_UNKNOWN = 0,
    GARNET_VT_JPEG_SUBSAMPLING_400,
    GARNET_VT_JPEG_SUBSAMPLING_420,
    GARNET_VT_JPEG_SUBSAMPLING_422_H,
    GARNET_VT_JPEG_SUBSAMPLING_422_V,
    GARNET_VT_JPEG_SUBSAMPLING_444,
};

enum garnet_vt_jpeg_output_format {
    GARNET_VT_JPEG_FMT_NATIVE_YUV = 0, /* NV12 for 4:2:0, planar YUV for 4:2:2/4:4:4, Y8 for 4:0:0 */
    GARNET_VT_JPEG_FMT_RGB8,
    GARNET_VT_JPEG_FMT_RGBA8,
    GARNET_VT_JPEG_FMT_ARGB8,
};

struct garnet_vt_jpeg_component {
    uint8_t id;
    uint8_t hSamp;
    uint8_t vSamp;
    uint8_t qTableSel;
    uint8_t dcTableSel;
    uint8_t acTableSel;
};

struct garnet_vt_jpeg_info {
    uint32_t width;
    uint32_t height;
    uint8_t precision;
    uint8_t componentCount;
    enum garnet_vt_jpeg_subsampling subsampling;
    struct garnet_vt_jpeg_component components[3];
    uint16_t restartInterval;
    uint8_t dqtMask;
    uint8_t dhtDcMask;
    uint8_t dhtAcMask;
    bool hasDri;
    bool usesDefaultHuffman;
    size_t sosMarkerOffset;
    size_t scanDataOffset;
    size_t scanDataBytes;
    size_t eoiOffset;
    size_t totalFrameBytes;
};

struct garnet_vt_jpeg_roi {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
};

struct garnet_vt_jpeg_plan {
    uint32_t width;
    uint32_t height;
    uint32_t codedWidth;
    uint32_t codedHeight;
    enum garnet_vt_jpeg_subsampling subsampling;
    enum garnet_vt_jpeg_output_format outputFormat;
    uint32_t planeCount;
    uint32_t planeWidth[3];
    uint32_t planeHeight[3];
    uint32_t planePitch[3];
    uint32_t planeOffset[3];
    uint64_t totalOutputBytes;
    uint32_t fcSpsInfo;
    uint32_t swizzleMode;
    uint32_t addrMode;
    struct garnet_vt_jpeg_roi crop;
    bool hasCrop;
};

static inline uint16_t garnet_vt_jpeg_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline uint32_t garnet_vt_jpeg_align_up(uint32_t val, uint32_t align) {
    const uint32_t rem = val & (align - 1u);
    return rem == 0u ? val : val + (align - rem);
}

static inline enum garnet_vt_jpeg_subsampling garnet_vt_jpeg_classify_subsampling(
    uint8_t componentCount, const struct garnet_vt_jpeg_component comps[3]) {
    if (componentCount == 1u) {
        return (comps[0].hSamp == 1u && comps[0].vSamp == 1u)
            ? GARNET_VT_JPEG_SUBSAMPLING_400
            : GARNET_VT_JPEG_SUBSAMPLING_UNKNOWN;
    }
    if (componentCount != 3u) return GARNET_VT_JPEG_SUBSAMPLING_UNKNOWN;
    if (comps[1].hSamp != 1u || comps[1].vSamp != 1u ||
        comps[2].hSamp != 1u || comps[2].vSamp != 1u) {
        return GARNET_VT_JPEG_SUBSAMPLING_UNKNOWN;
    }
    if (comps[0].hSamp == 2u && comps[0].vSamp == 2u) return GARNET_VT_JPEG_SUBSAMPLING_420;
    if (comps[0].hSamp == 2u && comps[0].vSamp == 1u) return GARNET_VT_JPEG_SUBSAMPLING_422_H;
    if (comps[0].hSamp == 1u && comps[0].vSamp == 2u) return GARNET_VT_JPEG_SUBSAMPLING_422_V;
    if (comps[0].hSamp == 1u && comps[0].vSamp == 1u) return GARNET_VT_JPEG_SUBSAMPLING_444;
    return GARNET_VT_JPEG_SUBSAMPLING_UNKNOWN;
}

static inline enum garnet_vt_jpeg_status garnet_vt_jpeg_parse_dqt(
    const uint8_t *seg, size_t segPayloadLen, uint8_t *dqtMask) {
    if (segPayloadLen == 0u) return GARNET_VT_JPEG_ERR_BAD_DQT;
    size_t pos = 0u;
    while (pos < segPayloadLen) {
        const uint8_t pqTq = seg[pos++];
        const uint8_t pq = (uint8_t)(pqTq >> 4);
        const uint8_t tq = (uint8_t)(pqTq & 0x0Fu);
        /* Baseline JPEG requires 8-bit quantization precision (Pq == 0) and table id 0..3. */
        if (pq != 0u || tq > 3u) return GARNET_VT_JPEG_ERR_BAD_DQT;
        if (segPayloadLen - pos < 64u) return GARNET_VT_JPEG_ERR_BAD_DQT;
        /* Reject all-zero quantization table which would divide-by-zero in inverse quantizers. */
        bool anyNonZero = false;
        for (size_t i = 0u; i < 64u; ++i) {
            if (seg[pos + i] != 0u) {
                anyNonZero = true;
                break;
            }
        }
        if (!anyNonZero) return GARNET_VT_JPEG_ERR_BAD_DQT;
        pos += 64u;
        *dqtMask |= (uint8_t)(1u << tq);
    }
    return GARNET_VT_JPEG_OK;
}

static inline enum garnet_vt_jpeg_status garnet_vt_jpeg_parse_dht(
    const uint8_t *seg, size_t segPayloadLen, uint8_t *dhtDcMask, uint8_t *dhtAcMask) {
    if (segPayloadLen == 0u) return GARNET_VT_JPEG_ERR_BAD_DHT;
    size_t pos = 0u;
    while (pos < segPayloadLen) {
        if (segPayloadLen - pos < 17u) return GARNET_VT_JPEG_ERR_BAD_DHT;
        const uint8_t tcTh = seg[pos++];
        const uint8_t tc = (uint8_t)(tcTh >> 4);
        const uint8_t th = (uint8_t)(tcTh & 0x0Fu);
        if (tc > 1u || th > 3u) return GARNET_VT_JPEG_ERR_BAD_DHT;

        uint32_t totalSyms = 0u;
        uint32_t codeSpace = 0u;
        for (uint32_t bits = 1u; bits <= 16u; ++bits) {
            const uint32_t cnt = seg[pos + bits - 1u];
            totalSyms += cnt;
            codeSpace = (codeSpace << 1) + cnt;
            if (codeSpace > (1u << bits)) return GARNET_VT_JPEG_ERR_BAD_DHT;
        }
        pos += 16u;
        const uint32_t maxSyms = (tc == 0u) ? 16u : 256u;
        if (totalSyms == 0u || totalSyms > maxSyms || segPayloadLen - pos < totalSyms) {
            return GARNET_VT_JPEG_ERR_BAD_DHT;
        }
        pos += totalSyms;
        if (tc == 0u) *dhtDcMask |= (uint8_t)(1u << th);
        else *dhtAcMask |= (uint8_t)(1u << th);
    }
    return GARNET_VT_JPEG_OK;
}

static inline enum garnet_vt_jpeg_status garnet_vt_jpeg_parse(
    const uint8_t *data, size_t size, bool allowDefaultHuffman, struct garnet_vt_jpeg_info *out) {
    if (!data || !out || size < 4u) return GARNET_VT_JPEG_ERR_INVALID_ARG;
    if (size > GARNET_VT_JPEG_MAX_BITSTREAM_BYTES) return GARNET_VT_JPEG_ERR_OVERFLOW;
    memset(out, 0, sizeof(*out));

    if (data[0] != 0xFFu || data[1] != 0xD8u) return GARNET_VT_JPEG_ERR_BAD_MARKER;

    size_t pos = 2u;
    bool seenSof0 = false;
    bool seenSos = false;

    while (pos < size) {
        if (data[pos] != 0xFFu) return GARNET_VT_JPEG_ERR_BAD_MARKER;
        while (pos < size && data[pos] == 0xFFu) ++pos;
        if (pos >= size) return GARNET_VT_JPEG_ERR_TRUNCATED;
        const uint8_t marker = data[pos++];

        if (marker == 0x00u || marker == 0xD8u) return GARNET_VT_JPEG_ERR_BAD_MARKER;
        if (marker == 0xD9u) {
            /* EOI before SOS is invalid. */
            return GARNET_VT_JPEG_ERR_BAD_SOS;
        }
        /* Standalone TEM / RST markers are invalid outside entropy-coded scans. */
        if (marker == 0x01u || (marker >= 0xD0u && marker <= 0xD7u)) {
            return GARNET_VT_JPEG_ERR_BAD_MARKER;
        }

        /* Reject progressive, extended sequential, lossless, differential, and arithmetic SOF markers. */
        if ((marker >= 0xC1u && marker <= 0xC3u) ||
            (marker >= 0xC5u && marker <= 0xC7u) ||
            (marker >= 0xC9u && marker <= 0xCBu) ||
            (marker >= 0xCDu && marker <= 0xCFu)) {
            return GARNET_VT_JPEG_ERR_UNSUPPORTED_SOF;
        }

        if (size - pos < 2u) return GARNET_VT_JPEG_ERR_TRUNCATED;
        const uint16_t segLen = garnet_vt_jpeg_be16(data + pos);
        if (segLen < 2u || size - pos < (size_t)segLen) return GARNET_VT_JPEG_ERR_TRUNCATED;
        const uint8_t *payload = data + pos + 2u;
        const size_t payloadLen = (size_t)segLen - 2u;
        const size_t markerStart = pos - 2u;
        pos += (size_t)segLen;

        if (marker == 0xC0u) {
            if (seenSof0) return GARNET_VT_JPEG_ERR_BAD_MARKER;
            if (payloadLen < 6u) return GARNET_VT_JPEG_ERR_TRUNCATED;
            const uint8_t precision = payload[0];
            const uint32_t height = garnet_vt_jpeg_be16(payload + 1u);
            const uint32_t width = garnet_vt_jpeg_be16(payload + 3u);
            const uint8_t nf = payload[5];
            if (precision != 8u) return GARNET_VT_JPEG_ERR_UNSUPPORTED_SOF;
            if (width < GARNET_VT_JPEG_MIN_DIM || height < GARNET_VT_JPEG_MIN_DIM ||
                width > GARNET_VT_JPEG_MAX_DIM || height > GARNET_VT_JPEG_MAX_DIM) {
                return GARNET_VT_JPEG_ERR_BAD_DIMENSIONS;
            }
            if ((nf != 1u && nf != 3u) || payloadLen != 6u + (size_t)nf * 3u) {
                return GARNET_VT_JPEG_ERR_UNSUPPORTED_SUBSAMPLING;
            }
            for (uint8_t i = 0u; i < nf; ++i) {
                const uint8_t cid = payload[6u + i * 3u];
                const uint8_t hv = payload[6u + i * 3u + 1u];
                const uint8_t tq = payload[6u + i * 3u + 2u];
                const uint8_t h = (uint8_t)(hv >> 4);
                const uint8_t v = (uint8_t)(hv & 0x0Fu);
                if (h == 0u || h > 4u || v == 0u || v > 4u || tq > 3u) {
                    return GARNET_VT_JPEG_ERR_UNSUPPORTED_SUBSAMPLING;
                }
                for (uint8_t j = 0u; j < i; ++j) {
                    if (out->components[j].id == cid) return GARNET_VT_JPEG_ERR_BAD_MARKER;
                }
                out->components[i].id = cid;
                out->components[i].hSamp = h;
                out->components[i].vSamp = v;
                out->components[i].qTableSel = tq;
            }
            const enum garnet_vt_jpeg_subsampling sub =
                garnet_vt_jpeg_classify_subsampling(nf, out->components);
            if (sub == GARNET_VT_JPEG_SUBSAMPLING_UNKNOWN) {
                return GARNET_VT_JPEG_ERR_UNSUPPORTED_SUBSAMPLING;
            }
            out->precision = precision;
            out->width = width;
            out->height = height;
            out->componentCount = nf;
            out->subsampling = sub;
            seenSof0 = true;
        } else if (marker == 0xDBu) {
            const enum garnet_vt_jpeg_status st = garnet_vt_jpeg_parse_dqt(payload, payloadLen, &out->dqtMask);
            if (st != GARNET_VT_JPEG_OK) return st;
        } else if (marker == 0xC4u) {
            const enum garnet_vt_jpeg_status st =
                garnet_vt_jpeg_parse_dht(payload, payloadLen, &out->dhtDcMask, &out->dhtAcMask);
            if (st != GARNET_VT_JPEG_OK) return st;
        } else if (marker == 0xDDu) {
            if (payloadLen != 2u) return GARNET_VT_JPEG_ERR_BAD_DRI;
            out->restartInterval = garnet_vt_jpeg_be16(payload);
            out->hasDri = true;
        } else if (marker == 0xDCu) {
            /* DNL (deferred height) is unsupported by baseline hardware decode. */
            return GARNET_VT_JPEG_ERR_BAD_DIMENSIONS;
        } else if (marker == 0xDAu) {
            if (!seenSof0) return GARNET_VT_JPEG_ERR_BAD_SOS;
            if (payloadLen < 4u) return GARNET_VT_JPEG_ERR_BAD_SOS;
            const uint8_t ns = payload[0];
            if (ns != out->componentCount || payloadLen != 1u + (size_t)ns * 2u + 3u) {
                return GARNET_VT_JPEG_ERR_BAD_SOS;
            }
            uint8_t matchedMask = 0u;
            for (uint8_t i = 0u; i < ns; ++i) {
                const uint8_t cs = payload[1u + i * 2u];
                const uint8_t tdTa = payload[1u + i * 2u + 1u];
                const uint8_t td = (uint8_t)(tdTa >> 4);
                const uint8_t ta = (uint8_t)(tdTa & 0x0Fu);
                if (td > 3u || ta > 3u) return GARNET_VT_JPEG_ERR_BAD_SOS;
                int found = -1;
                for (uint8_t c = 0u; c < out->componentCount; ++c) {
                    if (out->components[c].id == cs) {
                        found = (int)c;
                        break;
                    }
                }
                if (found < 0 || (matchedMask & (1u << (uint8_t)found)) != 0u) {
                    return GARNET_VT_JPEG_ERR_BAD_SOS;
                }
                matchedMask |= (uint8_t)(1u << (uint8_t)found);
                out->components[found].dcTableSel = td;
                out->components[found].acTableSel = ta;
            }
            const uint8_t ss = payload[1u + ns * 2u];
            const uint8_t se = payload[1u + ns * 2u + 1u];
            const uint8_t ahAl = payload[1u + ns * 2u + 2u];
            if (ss != 0u || se != 63u || ahAl != 0u) return GARNET_VT_JPEG_ERR_BAD_SOS;

            /* Every referenced DQT table must be present; DHT may use Annex K defaults only if opted in. */
            bool missingDht = false;
            for (uint8_t c = 0u; c < out->componentCount; ++c) {
                if ((out->dqtMask & (1u << out->components[c].qTableSel)) == 0u) {
                    return GARNET_VT_JPEG_ERR_MISSING_TABLE;
                }
                if ((out->dhtDcMask & (1u << out->components[c].dcTableSel)) == 0u ||
                    (out->dhtAcMask & (1u << out->components[c].acTableSel)) == 0u) {
                    missingDht = true;
                }
            }
            if (missingDht) {
                if (!allowDefaultHuffman) return GARNET_VT_JPEG_ERR_MISSING_TABLE;
                out->usesDefaultHuffman = true;
            }

            out->sosMarkerOffset = markerStart;
            out->scanDataOffset = pos;
            seenSos = true;
            break;
        }
        /* APP0..APP15, COM, and other benign metadata segments are skipped after bounds validation. */
    }

    if (!seenSof0 || !seenSos) return GARNET_VT_JPEG_ERR_TRUNCATED;

    /* Scan entropy-coded data through stuffed 0xFF00 and RST0..RST7 markers until EOI (0xFFD9). */
    uint8_t expectedRst = 0u;
    bool foundEoi = false;
    while (pos < size) {
        if (data[pos] != 0xFFu) {
            ++pos;
            continue;
        }
        const size_t ffPos = pos;
        while (pos < size && data[pos] == 0xFFu) ++pos;
        if (pos >= size) return GARNET_VT_JPEG_ERR_TRUNCATED;
        const uint8_t m = data[pos++];
        if (m == 0x00u) {
            /* Byte-stuffed 0xFF literal inside entropy-coded data. */
            continue;
        }
        if (m >= 0xD0u && m <= 0xD7u) {
            if (!out->hasDri || out->restartInterval == 0u) return GARNET_VT_JPEG_ERR_BAD_SCAN;
            if ((uint8_t)(m - 0xD0u) != expectedRst) return GARNET_VT_JPEG_ERR_BAD_SCAN;
            expectedRst = (uint8_t)((expectedRst + 1u) & 7u);
            continue;
        }
        if (m == 0xD9u) {
            out->scanDataBytes = ffPos - out->scanDataOffset;
            out->eoiOffset = ffPos;
            out->totalFrameBytes = pos;
            foundEoi = true;
            break;
        }
        /* Unexpected non-RST/non-EOI marker inside single-scan baseline entropy stream. */
        return GARNET_VT_JPEG_ERR_BAD_SCAN;
    }

    if (!foundEoi || out->scanDataBytes == 0u) return GARNET_VT_JPEG_ERR_TRUNCATED;
    return GARNET_VT_JPEG_OK;
}

static inline enum garnet_vt_jpeg_status garnet_vt_jpeg_plan_decode(
    const struct garnet_vt_jpeg_info *info,
    enum garnet_vt_jpeg_output_format outFmt,
    uint32_t swizzleMode,
    const struct garnet_vt_jpeg_roi *crop,
    struct garnet_vt_jpeg_plan *plan) {
    if (!info || !plan) return GARNET_VT_JPEG_ERR_INVALID_ARG;
    if (info->width < GARNET_VT_JPEG_MIN_DIM || info->height < GARNET_VT_JPEG_MIN_DIM ||
        info->width > GARNET_VT_JPEG_MAX_DIM || info->height > GARNET_VT_JPEG_MAX_DIM) {
        return GARNET_VT_JPEG_ERR_BAD_DIMENSIONS;
    }
    if (swizzleMode > GARNET_JPEG5_SWIZZLE_256KB_2D) return GARNET_VT_JPEG_ERR_INVALID_ARG;

    memset(plan, 0, sizeof(*plan));
    plan->width = info->width;
    plan->height = info->height;
    plan->subsampling = info->subsampling;
    plan->outputFormat = outFmt;
    plan->swizzleMode = swizzleMode;
    plan->addrMode = (swizzleMode == GARNET_JPEG5_SWIZZLE_LINEAR)
        ? GARNET_JPEG5_TILE_LINEAR
        : GARNET_JPEG5_TILE_8X8;

    uint32_t mcuW = 8u, mcuH = 8u;
    switch (info->subsampling) {
    case GARNET_VT_JPEG_SUBSAMPLING_420:   mcuW = 16u; mcuH = 16u; break;
    case GARNET_VT_JPEG_SUBSAMPLING_422_H: mcuW = 16u; mcuH = 8u;  break;
    case GARNET_VT_JPEG_SUBSAMPLING_422_V: mcuW = 8u;  mcuH = 16u; break;
    case GARNET_VT_JPEG_SUBSAMPLING_444:
    case GARNET_VT_JPEG_SUBSAMPLING_400:   mcuW = 8u;  mcuH = 8u;  break;
    default: return GARNET_VT_JPEG_ERR_UNSUPPORTED_SUBSAMPLING;
    }

    plan->codedWidth = garnet_vt_jpeg_align_up(info->width, mcuW);
    plan->codedHeight = garnet_vt_jpeg_align_up(info->height, mcuH);

    if (crop && (crop->width != 0u || crop->height != 0u)) {
        if ((crop->x & 15u) != 0u || (crop->y & 15u) != 0u ||
            crop->width == 0u || crop->height == 0u ||
            (crop->width & 15u) != 0u || (crop->height & 15u) != 0u ||
            crop->x > plan->codedWidth || crop->y > plan->codedHeight ||
            crop->width > plan->codedWidth - crop->x ||
            crop->height > plan->codedHeight - crop->y) {
            return GARNET_VT_JPEG_ERR_BAD_DIMENSIONS;
        }
        plan->crop = *crop;
        plan->hasCrop = true;
    }

    const uint32_t effW = plan->hasCrop ? plan->crop.width : plan->codedWidth;
    const uint32_t effH = plan->hasCrop ? plan->crop.height : plan->codedHeight;

    switch (outFmt) {
    case GARNET_VT_JPEG_FMT_RGB8:
        plan->fcSpsInfo = 1u | (1u << 5) | (0xFFu << 8);
        plan->planeCount = 1u;
        plan->planeWidth[0] = effW;
        plan->planeHeight[0] = effH;
        plan->planePitch[0] = garnet_vt_jpeg_align_up(effW * 3u, GARNET_VT_JPEG_PITCH_ALIGN);
        break;
    case GARNET_VT_JPEG_FMT_RGBA8:
        plan->fcSpsInfo = 1u | (1u << 4) | (0xFFu << 8);
        plan->planeCount = 1u;
        plan->planeWidth[0] = effW;
        plan->planeHeight[0] = effH;
        plan->planePitch[0] = garnet_vt_jpeg_align_up(effW * 4u, GARNET_VT_JPEG_PITCH_ALIGN);
        break;
    case GARNET_VT_JPEG_FMT_ARGB8:
        plan->fcSpsInfo = 1u | (1u << 4) | (1u << 5) | (0xFFu << 8);
        plan->planeCount = 1u;
        plan->planeWidth[0] = effW;
        plan->planeHeight[0] = effH;
        plan->planePitch[0] = garnet_vt_jpeg_align_up(effW * 4u, GARNET_VT_JPEG_PITCH_ALIGN);
        break;
    case GARNET_VT_JPEG_FMT_NATIVE_YUV:
        if (info->subsampling == GARNET_VT_JPEG_SUBSAMPLING_400) {
            plan->planeCount = 1u;
            plan->planeWidth[0] = effW;
            plan->planeHeight[0] = effH;
            plan->planePitch[0] = garnet_vt_jpeg_align_up(effW, GARNET_VT_JPEG_PITCH_ALIGN);
        } else if (info->subsampling == GARNET_VT_JPEG_SUBSAMPLING_420) {
            /* Semi-planar NV12: Y plane + interleaved UV plane of identical pitch. */
            plan->planeCount = 2u;
            plan->planeWidth[0] = effW;
            plan->planeHeight[0] = effH;
            plan->planePitch[0] = garnet_vt_jpeg_align_up(effW, GARNET_VT_JPEG_PITCH_ALIGN);
            plan->planeWidth[1] = effW >> 1;
            plan->planeHeight[1] = effH >> 1;
            plan->planePitch[1] = plan->planePitch[0];
        } else {
            /* 3-plane Y/U/V planar layout for 4:2:2H, 4:2:2V, and 4:4:4. */
            const uint32_t cw = (info->subsampling == GARNET_VT_JPEG_SUBSAMPLING_422_H) ? (effW >> 1) : effW;
            const uint32_t ch = (info->subsampling == GARNET_VT_JPEG_SUBSAMPLING_422_V) ? (effH >> 1) : effH;
            plan->planeCount = 3u;
            plan->planeWidth[0] = effW;
            plan->planeHeight[0] = effH;
            plan->planePitch[0] = garnet_vt_jpeg_align_up(effW, GARNET_VT_JPEG_PITCH_ALIGN);
            plan->planeWidth[1] = cw;
            plan->planeHeight[1] = ch;
            plan->planePitch[1] = garnet_vt_jpeg_align_up(cw, GARNET_VT_JPEG_PITCH_ALIGN);
            plan->planeWidth[2] = cw;
            plan->planeHeight[2] = ch;
            plan->planePitch[2] = plan->planePitch[1];
        }
        break;
    default:
        return GARNET_VT_JPEG_ERR_INVALID_ARG;
    }

    uint64_t cursor = 0ull;
    for (uint32_t p = 0u; p < plan->planeCount; ++p) {
        const uint64_t planeBytes = (uint64_t)plan->planePitch[p] * (uint64_t)plan->planeHeight[p];
        if (planeBytes == 0ull || planeBytes > GARNET_VT_JPEG_MAX_OUTPUT_BYTES) {
            return GARNET_VT_JPEG_ERR_OVERFLOW;
        }
        const uint64_t alignedBytes = (planeBytes + 255ull) & ~255ull;
        if (cursor > GARNET_VT_JPEG_MAX_OUTPUT_BYTES || alignedBytes > GARNET_VT_JPEG_MAX_OUTPUT_BYTES - cursor) {
            return GARNET_VT_JPEG_ERR_OVERFLOW;
        }
        plan->planeOffset[p] = (uint32_t)cursor;
        cursor += alignedBytes;
    }
    plan->totalOutputBytes = cursor;
    return GARNET_VT_JPEG_OK;
}

static inline bool garnet_vt_jpeg_emit_reg(uint32_t *ib, size_t cap, size_t *used,
                                           uint32_t reg, uint32_t cond, uint32_t type, uint32_t val) {
    if (*used + 2u > cap) return false;
    ib[(*used)++] = GARNET_JPEG5_PKTJ(reg, cond, type);
    ib[(*used)++] = val;
    return true;
}

/*
 * Build a VCN 5.0 (RDECODE_JPEG_VER_3) JRBC decode indirect buffer matching
 * Mesa ac_vcn_dec.c vcn_jpeg_build_decode_cmd.
 */
static inline enum garnet_vt_jpeg_status garnet_vt_jpeg_build_ib(
    const struct garnet_vt_jpeg_plan *plan,
    uint64_t bitstreamVa,
    uint32_t bitstreamBytes,
    uint64_t outputVa,
    uint32_t *ibWords,
    size_t capacityDwords,
    size_t *outDwords) {
    if (!plan || !ibWords || !outDwords || plan->planeCount == 0u || plan->planeCount > 3u) {
        return GARNET_VT_JPEG_ERR_INVALID_ARG;
    }
    if (bitstreamVa == 0ull || (bitstreamVa & (GARNET_VT_JPEG_BITSTREAM_VA_ALIGN - 1ull)) != 0ull ||
        bitstreamBytes == 0u || bitstreamBytes > GARNET_VT_JPEG_MAX_BITSTREAM_BYTES ||
        outputVa == 0ull || (outputVa & 255ull) != 0ull) {
        return GARNET_VT_JPEG_ERR_INVALID_ARG;
    }
    if (capacityDwords > GARNET_VT_JPEG_MAX_IB_DWORDS) capacityDwords = GARNET_VT_JPEG_MAX_IB_DWORDS;

    /* The engine fetches whole blocks: with any other size its read pointer never meets the end. */
    const uint32_t alignedBsBytes = garnet_vt_jpeg_align_up(bitstreamBytes, GARNET_VT_JPEG_BITSTREAM_ALIGN);
    const uint32_t bsWptr = alignedBsBytes >> 2;
    size_t used = 0u;

#define EMIT(r, c, t, v) \
    do { if (!garnet_vt_jpeg_emit_reg(ibWords, capacityDwords, &used, (r), (c), (t), (v))) \
        return GARNET_VT_JPEG_ERR_OVERFLOW; } while (0)

    /* Soft reset assert + SCLK domain poll + deassert + poll. */
    EMIT(GARNET_JPEG5_REG_DEC_SOFT_RST_1, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, 1u);
    EMIT(GARNET_JPEG5_REG_JRBC_COND_RD_TIMER, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, 0x01400200u);
    EMIT(GARNET_JPEG5_REG_JRBC_REF_DATA, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, 1u << 16);
    EMIT(GARNET_JPEG5_REG_DEC_SOFT_RST_1, GARNET_JPEG5_PKTJ_COND3, GARNET_JPEG5_PKTJ_TYPE3, 1u << 16);
    EMIT(GARNET_JPEG5_REG_DEC_SOFT_RST_1, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, 0u);
    EMIT(GARNET_JPEG5_REG_JRBC_REF_DATA, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, 0u);
    EMIT(GARNET_JPEG5_REG_DEC_SOFT_RST_1, GARNET_JPEG5_PKTJ_COND3, GARNET_JPEG5_PKTJ_TYPE3, 1u << 16);

    /* Bitstream read BAR and ring window. */
    EMIT(GARNET_JPEG5_REG_LMI_RD_BAR_HI_1, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, (uint32_t)(bitstreamVa >> 32));
    EMIT(GARNET_JPEG5_REG_LMI_RD_BAR_LO_1, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, (uint32_t)bitstreamVa);
    EMIT(GARNET_JPEG5_REG_RB_BASE, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, 0u);
    EMIT(GARNET_JPEG5_REG_RB_SIZE, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, 0xFFFFFFF0u);
    EMIT(GARNET_JPEG5_REG_RB_WPTR, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, bsWptr);

    /* Pitch and tiling mode. */
    if (plan->fcSpsInfo != 0u) {
        EMIT(GARNET_JPEG5_REG_PITCH_1, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, plan->planePitch[0]);
        EMIT(GARNET_JPEG5_REG_UV_PITCH_1, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, plan->planePitch[1]);
    } else {
        EMIT(GARNET_JPEG5_REG_PITCH_1, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, plan->planePitch[0] >> 4);
        EMIT(GARNET_JPEG5_REG_UV_PITCH_1, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, plan->planePitch[1] >> 4);
    }
    EMIT(GARNET_JPEG5_REG_DEC_ADDR_MODE_1, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0,
         plan->addrMode | (plan->addrMode << 2));
    EMIT(GARNET_JPEG5_REG_DEC_Y_TILING_1, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, plan->swizzleMode);
    EMIT(GARNET_JPEG5_REG_DEC_UV_TILING_1, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, plan->swizzleMode);

    /* Output surface write BAR and plane base offsets. */
    EMIT(GARNET_JPEG5_REG_LMI_WR_BAR_HI_1, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, (uint32_t)(outputVa >> 32));
    EMIT(GARNET_JPEG5_REG_LMI_WR_BAR_LO_1, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, (uint32_t)outputVa);
    EMIT(GARNET_JPEG5_REG_LUMA_BASE0_0, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, plan->planeOffset[0]);
    EMIT(GARNET_JPEG5_REG_CHROMA_BASE0_0, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0,
         plan->planeCount > 1u ? plan->planeOffset[1] : 0u);
    EMIT(GARNET_JPEG5_REG_CHROMAV_BASE0_0, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0,
         plan->planeCount > 2u ? plan->planeOffset[2] : 0u);

    /* ROI crop registers. */
    if (plan->hasCrop) {
        EMIT(GARNET_JPEG5_REG_ROI_CROP_START, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0,
             (plan->crop.y << 16) | plan->crop.x);
        EMIT(GARNET_JPEG5_REG_ROI_CROP_STRIDE, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0,
             (plan->crop.height << 16) | plan->crop.width);
    } else {
        EMIT(GARNET_JPEG5_REG_ROI_CROP_START, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, 0u);
        EMIT(GARNET_JPEG5_REG_ROI_CROP_STRIDE, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, (1u << 16) | 1u);
    }

    /* Optional hardware format converter (YCbCr -> RGB/RGBA). */
    if (plan->fcSpsInfo != 0u) {
        EMIT(GARNET_JPEG5_REG_FC_TIMEOUT_CNT, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, 4244373504u);
        EMIT(GARNET_JPEG5_REG_FC_SPS_INFO, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, plan->fcSpsInfo);
        EMIT(GARNET_JPEG5_REG_FC_R_COEF, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, 256u | (0u << 10) | (403u << 20));
        EMIT(GARNET_JPEG5_REG_FC_G_COEF, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, 256u | (976u << 10) | (904u << 20));
        EMIT(GARNET_JPEG5_REG_FC_B_COEF, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, 256u | (475u << 10) | (0u << 20));
        EMIT(GARNET_JPEG5_REG_FC_VUP_COEF_CNTL0, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, 128u | (384u << 16));
        EMIT(GARNET_JPEG5_REG_FC_VUP_COEF_CNTL1, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, 384u | (128u << 16));
        EMIT(GARNET_JPEG5_REG_FC_VUP_COEF_CNTL2, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, 128u | (384u << 16));
        EMIT(GARNET_JPEG5_REG_FC_VUP_COEF_CNTL3, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, 384u | (128u << 16));
        EMIT(GARNET_JPEG5_REG_FC_HUP_COEF_CNTL0, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, 128u | (384u << 16));
        EMIT(GARNET_JPEG5_REG_FC_HUP_COEF_CNTL1, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, 384u | (128u << 16));
        EMIT(GARNET_JPEG5_REG_FC_HUP_COEF_CNTL2, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, 128u | (384u << 16));
        EMIT(GARNET_JPEG5_REG_FC_HUP_COEF_CNTL3, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, 384u | (128u << 16));
    } else {
        EMIT(GARNET_JPEG5_REG_FC_SPS_INFO, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0,
             1u | (1u << 5) | (255u << 8));
    }

    EMIT(GARNET_JPEG5_REG_TIER_CNTL2_1, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, 0u);
    EMIT(GARNET_JPEG5_REG_OUTBUF_RPTR_1, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, 0u);
    EMIT(GARNET_JPEG5_REG_OUTBUF_CNTL_1, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0,
         (0x00001587u & ~0x00000180u) | (1u << 7) | (1u << 6));
    EMIT(GARNET_JPEG5_REG_INT_EN, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, 0xFFFFFFFEu);

    uint32_t cntl = 0x6u;
    if (plan->hasCrop) cntl |= (1u << 24);
    if (plan->fcSpsInfo != 0u) cntl |= (1u << 16) | (1u << 18);
    EMIT(GARNET_JPEG5_REG_CNTL, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, cntl);

    /* Wait for JBSI bitstream fetch completion and output buffer idle. */
    EMIT(GARNET_JPEG5_REG_JRBC_REF_DATA, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, bsWptr);
    EMIT(GARNET_JPEG5_REG_JRBC_COND_RD_TIMER, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, 0x01400200u);
    EMIT(GARNET_JPEG5_REG_RB_RPTR, GARNET_JPEG5_PKTJ_COND3, GARNET_JPEG5_PKTJ_TYPE3, 0xFFFFFFFFu);

    EMIT(GARNET_JPEG5_REG_JRBC_REF_DATA, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, 0xFFFFFFFFu);
    EMIT(GARNET_JPEG5_REG_OUTBUF_WPTR_1, GARNET_JPEG5_PKTJ_COND3, GARNET_JPEG5_PKTJ_TYPE3, 0x00000001u);

    if (plan->fcSpsInfo != 0u) {
        EMIT(GARNET_JPEG5_REG_JRBC_REF_DATA, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, 0u);
        EMIT(GARNET_JPEG5_REG_INT_STAT, GARNET_JPEG5_PKTJ_COND3, GARNET_JPEG5_PKTJ_TYPE3, cntl | (0x7u << 16));
    }

    /* Stop engine. */
    EMIT(GARNET_JPEG5_REG_CNTL, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0, 0x4u);

#undef EMIT
    *outDwords = used;
    return GARNET_VT_JPEG_OK;
}

#ifdef __cplusplus
}
#endif
