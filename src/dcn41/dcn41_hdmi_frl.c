/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * DCN 4.01 HPO HDMI 2.1 FRL register engine & pure-integer Tri-Byte planner.
 */
#include "dcn41_hdmi_frl.h"

#define DCN41_FRL_POLL_ITERS  200u
#define DCN41_FRL_POLL_US     10u
#define DCN41_FRL_BAD_RD      0xFFFFFFFFu
#define DCN41_FRL_ACR_MAX_HZ  1500u

static void zero_tb_params(struct dcn41_frl_tb_params *out)
{
    out->status = DCN41_FRL_E_ARG;
    out->borrow_mode = DCN41_FRL_BORROW_NONE;
    out->h_active = 0u;
    out->h_blank = 0u;
    out->tb_active = 0u;
    out->tb_blank = 0u;
    out->hc_active_target = 0u;
    out->hc_blank_target = 0u;
    out->tb_borrowed = 0u;
    out->c_frl_line = 0u;
    out->c_frl_available = 0u;
    out->c_frl_payload = 0u;
    out->audio_packets_line = 0u;
    out->blank_audio_min = 0u;
}

static uint64_t ceil_div_u64(uint64_t num, uint64_t den)
{
    if (den == 0u) {
        return 0u;
    }
    return (num + den - 1u) / den;
}

static bool io_valid(const struct dcn41_hdmi_frl_io *io)
{
    return (io != NULL) && (io->rd_seg != NULL) &&
           (io->wr_seg != NULL) && (io->delay_us != NULL);
}

static int io_rd(const struct dcn41_hdmi_frl_io *io, uint32_t seg,
                 uint32_t off, uint32_t *out)
{
    uint32_t val = io->rd_seg(io->cookie, seg, off);
    if (val == DCN41_FRL_BAD_RD) {
        return DCN41_FRL_E_IO;
    }
    *out = val;
    return DCN41_FRL_OK;
}

static int io_wr(const struct dcn41_hdmi_frl_io *io, uint32_t seg,
                 uint32_t off, uint32_t val)
{
    if (!io->wr_seg(io->cookie, seg, off, val)) {
        return DCN41_FRL_E_IO;
    }
    return DCN41_FRL_OK;
}

static int io_rmw(const struct dcn41_hdmi_frl_io *io, uint32_t seg,
                  uint32_t off, uint32_t mask, uint32_t bits)
{
    uint32_t cur = 0u;
    int rc = io_rd(io, seg, off, &cur);
    if (rc != DCN41_FRL_OK) {
        return rc;
    }
    return io_wr(io, seg, off, (cur & ~mask) | (bits & mask));
}

static int io_wait_mask(const struct dcn41_hdmi_frl_io *io, uint32_t seg,
                        uint32_t off, uint32_t mask, uint32_t want,
                        uint32_t step_us, uint32_t retries)
{
    for (uint32_t i = 0u; ; ++i) {
        uint32_t cur = 0u;
        int rc = io_rd(io, seg, off, &cur);
        if (rc != DCN41_FRL_OK) {
            return rc;
        }
        if ((cur & mask) == want) {
            return DCN41_FRL_OK;
        }
        if (i >= retries) {
            return DCN41_FRL_E_TIMEOUT;
        }
        io->delay_us(io->cookie, step_us);
    }
}

bool dcn41_hdmi_frl_rate_info(uint8_t rate_code, struct dcn41_frl_rate_info *out)
{
    static const uint8_t kLanes[6] = { 3u, 3u, 4u, 4u, 4u, 4u };
    static const uint8_t kGbps[6]  = { 3u, 6u, 6u, 8u, 10u, 12u };
    uint8_t idx;
    uint64_t lane_khz;

    if (out == NULL || rate_code < DCN41_FRL_RATE_MIN || rate_code > DCN41_FRL_RATE_MAX) {
        return false;
    }
    idx = (uint8_t)(rate_code - 1u);
    lane_khz = (uint64_t)kGbps[idx] * 1000000ULL;

    out->rate_code = rate_code;
    out->lanes = kLanes[idx];
    out->lane_gbps = kGbps[idx];
    out->char_clk_khz = (uint32_t)((lane_khz + 9ULL) / 18ULL);
    out->raw_kbps = (uint64_t)kLanes[idx] * lane_khz;
    return true;
}

enum dcn41_frl_status dcn41_hdmi_frl_calc_tb_params(const struct dcn41_frl_tb_input *in,
                                                    struct dcn41_frl_tb_params *out)
{
    struct dcn41_frl_rate_info rate;
    uint64_t h_total;
    uint64_t c_frl_sb;
    uint64_t overhead_max_ppm;
    uint64_t f_pclk_max_hz;
    uint64_t r_bit_min_bps;
    uint64_t r_frl_char_min_hz;
    uint64_t r_eff_hz;
    uint64_t c_frl_line;
    uint64_t c_frl_available;
    uint64_t audio_reserve_hz;
    uint64_t ap_x4;
    uint64_t f_ap_hz;
    uint64_t r_ap_hz;
    uint64_t audio_packets_line;
    uint64_t blank_audio_min;

    if (in == NULL || out == NULL) {
        return DCN41_FRL_E_ARG;
    }
    zero_tb_params(out);

    if (!dcn41_hdmi_frl_rate_info(in->frl_rate_code, &rate) ||
        in->pixel_clock_khz == 0u || in->h_active == 0u || in->h_blank == 0u ||
        in->h_active > 0x7FFFu || in->h_blank > 0x7FFFu ||
        (in->bpc != 8u && in->bpc != 10u && in->bpc != 12u) ||
        in->pixel_encoding > DCN41_FRL_ENC_YCBCR420) {
        return DCN41_FRL_E_ARG;
    }

    if (in->compressed != 0u) {
        if (in->dsc_slices_h == 0u || in->dsc_slice_width == 0u ||
            in->dsc_bpp_x16 < 128u || in->dsc_bpp_x16 > 1024u) {
            return DCN41_FRL_E_ARG;
        }
    }

    h_total = (uint64_t)in->h_active + (uint64_t)in->h_blank;
    c_frl_sb = 4ULL * (uint64_t)DCN41_FRL_C_CB + (uint64_t)rate.lanes;
    /* overhead_min = (lanes + 32 + 2.5) / c_frl_sb; overhead_max = overhead_min + 0.003 */
    overhead_max_ppm = ceil_div_u64((2ULL * (uint64_t)rate.lanes + 69ULL) * 1000000ULL,
                                    2ULL * c_frl_sb) + 3000ULL;
    /* +0.5% pixel clock tolerance */
    f_pclk_max_hz = (uint64_t)in->pixel_clock_khz * 1005ULL;
    /* -300 ppm FRL bit-rate tolerance */
    r_bit_min_bps = (uint64_t)rate.lane_gbps * 999700000ULL;
    r_frl_char_min_hz = ((uint64_t)rate.lanes * r_bit_min_bps) / 18ULL;
    r_eff_hz = (r_frl_char_min_hz * (1000000ULL - overhead_max_ppm)) / 1000000ULL;

    c_frl_line = (h_total * r_frl_char_min_hz) / f_pclk_max_hz;
    c_frl_available = (c_frl_line * (1000000ULL - overhead_max_ppm)) / 1000000ULL;

    /* Audio blanking reservation (matches HDMI 2.1a Section 6.5.3 / lib_frl_cap_check). */
    audio_reserve_hz = (in->compressed != 0u) ? 192000ULL : 0ULL;
    ap_x4 = (in->audio_channels > 2u) ? 4ULL : 1ULL;
    f_ap_hz = ((uint64_t)in->audio_sample_hz * ap_x4) / 4ULL;
    if (audio_reserve_hz > f_ap_hz) {
        f_ap_hz = audio_reserve_hz;
    }
    r_ap_hz = ceil_div_u64((f_ap_hz + 2ULL * (uint64_t)DCN41_FRL_ACR_MAX_HZ) * 1001ULL, 1000ULL);
    audio_packets_line = ceil_div_u64(r_ap_hz * h_total, f_pclk_max_hz);
    blank_audio_min = 32ULL + 32ULL * audio_packets_line;

    out->h_active = in->h_active;
    out->h_blank = in->h_blank;
    out->c_frl_line = (uint32_t)c_frl_line;
    out->c_frl_available = (uint32_t)c_frl_available;
    out->audio_packets_line = (uint32_t)audio_packets_line;
    out->blank_audio_min = (uint32_t)blank_audio_min;

    /* Scale rates to kHz for overflow-free 64-bit cross-multiplication in borrow checks. */
    uint64_t f_pclk_max_khz = ceil_div_u64(f_pclk_max_hz, 1000ULL);
    uint64_t r_eff_khz = r_eff_hz / 1000ULL;
    if (f_pclk_max_khz == 0u || r_eff_khz == 0u) {
        out->status = DCN41_FRL_E_MARGIN;
        return out->status;
    }

    if (in->compressed == 0u) {
        uint64_t k_420 = (in->pixel_encoding == DCN41_FRL_ENC_YCBCR420) ? 2ULL : 1ULL;
        uint64_t k_cd_num = (in->pixel_encoding == DCN41_FRL_ENC_YCBCR422) ? 8ULL : (uint64_t)in->bpc;
        uint64_t tb_active = ceil_div_u64((uint64_t)in->h_active * k_cd_num, 8ULL * k_420);
        uint64_t tb_blank = ceil_div_u64((uint64_t)in->h_blank * k_cd_num, 8ULL * k_420);
        uint64_t blank_scaled = ((uint64_t)in->h_blank * k_cd_num) / (8ULL * k_420);
        uint64_t rc_overhead = 32ULL * (1ULL + audio_packets_line) + 7ULL;
        uint64_t c_frl_free = (blank_scaled > rc_overhead) ? (blank_scaled - rc_overhead) : 0ULL;
        uint64_t rc_raw = (7ULL * c_frl_free) / 8ULL;
        uint64_t c_frl_rc_savings = (rc_raw > 4ULL) ? (rc_raw - 4ULL) : 0ULL;

        out->tb_active = (uint32_t)tb_active;
        out->tb_blank = (uint32_t)tb_blank;

        if (tb_blank < blank_audio_min) {
            out->status = DCN41_FRL_E_AUDIO_BW;
            return out->status;
        }

        /* Check blanking time: t_blank_ref >= t_blank_min  <=>  h_blank * r_eff >= tb_blank * f_pclk_max */
        if ((uint64_t)in->h_blank * r_eff_khz < tb_blank * f_pclk_max_khz) {
            out->status = DCN41_FRL_E_BORROW;
            return out->status;
        }

        /* Check active time: t_active_ref >= t_active_min  <=>  2 * h_active * r_eff >= 3 * tb_active * f_pclk_max */
        uint64_t lhs_act = 2ULL * (uint64_t)in->h_active * r_eff_khz;
        uint64_t rhs_act = 3ULL * tb_active * f_pclk_max_khz;
        if (lhs_act >= rhs_act) {
            out->borrow_mode = DCN41_FRL_BORROW_NONE;
            out->tb_borrowed = 0u;
        } else {
            uint64_t diff = rhs_act - lhs_act;
            uint64_t tb_total = tb_active + tb_blank;
            uint64_t tb_borrowed = ceil_div_u64(diff * tb_total, 2ULL * r_eff_khz * h_total);
            out->borrow_mode = DCN41_FRL_BORROW_FROM_BLANK;
            out->tb_borrowed = (uint32_t)tb_borrowed;
            if (tb_borrowed > DCN41_FRL_TB_BORROWED_MAX) {
                out->status = DCN41_FRL_E_MAX_BORROW;
                return out->status;
            }
        }

        uint64_t payload = ceil_div_u64(3ULL * tb_active, 2ULL) + tb_blank;
        if (payload > c_frl_rc_savings) {
            payload -= c_frl_rc_savings;
        } else {
            payload = 0u;
        }
        out->c_frl_payload = (uint32_t)payload;
        if (payload > c_frl_available) {
            out->status = DCN41_FRL_E_MARGIN;
            return out->status;
        }

        out->status = DCN41_FRL_OK;
        return out->status;
    }

    /* Compressed (DSC 1.2a) HDMI 2.1a Tri-Byte calculation. */
    {
        uint64_t chunk_bytes = ceil_div_u64((uint64_t)in->dsc_bpp_x16 * (uint64_t)in->dsc_slice_width, 128ULL);
        uint64_t bytes_target = (uint64_t)in->dsc_slices_h * chunk_bytes;
        uint64_t hc_active_target = ceil_div_u64(bytes_target, 3ULL);
        uint64_t hc_blank_est1 = ceil_div_u64(hc_active_target * (uint64_t)in->h_blank, (uint64_t)in->h_active);
        uint64_t hc_blank_est2 = (hc_blank_est1 > blank_audio_min) ? hc_blank_est1 : blank_audio_min;

        if (hc_active_target == 0u || hc_active_target > 0x7FFFu ||
            2ULL * c_frl_available < 3ULL * hc_active_target) {
            out->status = DCN41_FRL_E_MARGIN;
            return out->status;
        }

        uint64_t hc_blank_cap = (2ULL * c_frl_available - 3ULL * hc_active_target) / 2ULL;
        uint64_t hc_blank_min_val = (hc_blank_est2 < hc_blank_cap) ? hc_blank_est2 : hc_blank_cap;
        uint64_t hc_blank_target = 4ULL * (hc_blank_min_val / 4ULL);

        out->hc_active_target = (uint32_t)hc_active_target;
        out->hc_blank_target = (uint32_t)hc_blank_target;

        if (hc_blank_target < blank_audio_min || hc_blank_target > 0x7FFFu) {
            out->status = DCN41_FRL_E_AUDIO_BW;
            return out->status;
        }

        /* Compare t_active_1 = hc_active / f_tb_avg vs t_active_2 = 1.5 * hc_active / r_eff.
         * Since f_tb_avg = f_pclk_max * hc_total / h_total:
         *   t_active_2 > t_active_1  <=>  3 * f_pclk_max * hc_total > 2 * r_eff * h_total
         */
        uint64_t hc_total = hc_active_target + hc_blank_target;
        uint64_t lhs_t2 = 3ULL * f_pclk_max_khz * hc_total;
        uint64_t rhs_t1 = 2ULL * r_eff_khz * h_total;

        if (lhs_t2 > rhs_t1) {
            uint64_t diff = lhs_t2 - rhs_t1;
            uint64_t tb_borrowed = ceil_div_u64(hc_active_target * diff, rhs_t1);
            out->tb_borrowed = (uint32_t)tb_borrowed;
            if (tb_borrowed > DCN41_FRL_TB_BORROWED_MAX) {
                out->status = DCN41_FRL_E_MAX_BORROW;
                return out->status;
            }
            /* t_active_target = t_active_2 vs t_active_ref = h_active / f_pclk_max */
            uint64_t t2_scaled = 3ULL * hc_active_target * f_pclk_max_khz;
            uint64_t tref_scaled = 2ULL * (uint64_t)in->h_active * r_eff_khz;
            if (t2_scaled < tref_scaled) {
                out->borrow_mode = DCN41_FRL_BORROW_FROM_ACTIVE;
            } else if (t2_scaled > tref_scaled) {
                out->borrow_mode = DCN41_FRL_BORROW_FROM_BLANK;
            } else {
                out->borrow_mode = DCN41_FRL_BORROW_NONE;
            }
        } else {
            out->tb_borrowed = 0u;
            /* t_active_target = t_active_1 vs t_active_ref <=> hc_active * h_total vs h_active * hc_total */
            uint64_t t1_cmp = hc_active_target * h_total;
            uint64_t tref_cmp = (uint64_t)in->h_active * hc_total;
            if (t1_cmp < tref_cmp) {
                out->borrow_mode = DCN41_FRL_BORROW_FROM_ACTIVE;
            } else if (t1_cmp > tref_cmp) {
                out->borrow_mode = DCN41_FRL_BORROW_FROM_BLANK;
            } else {
                out->borrow_mode = DCN41_FRL_BORROW_NONE;
            }
        }

        uint64_t payload = ceil_div_u64(3ULL * hc_active_target, 2ULL) + hc_blank_target;
        out->c_frl_payload = (uint32_t)payload;
        if (payload > c_frl_available) {
            out->status = DCN41_FRL_E_MARGIN;
            return out->status;
        }

        out->status = DCN41_FRL_OK;
        return out->status;
    }
}

size_t dcn41_hdmi_frl_register_table(const struct dcn41_hpo_hdmi_reg_ref **out_table)
{
    static const struct dcn41_hpo_hdmi_reg_ref kRegs[] = {
        { 1u, DCN41_SEG1_DCCG_GATE_DISABLE_CNTL4,         "DCCG_GATE_DISABLE_CNTL4" },
        { 1u, DCN41_SEG1_DTBCLK_P_CNTL,                   "DTBCLK_P_CNTL" },
        { 1u, DCN41_SEG1_DCCG_GATE_DISABLE_CNTL5,         "DCCG_GATE_DISABLE_CNTL5" },
        { 1u, DCN41_SEG1_DCCG_GATE_DISABLE_CNTL2,         "DCCG_GATE_DISABLE_CNTL2" },
        { 1u, DCN41_SEG1_DCCG_GATE_DISABLE_CNTL6,         "DCCG_GATE_DISABLE_CNTL6" },
        { 2u, DCN41_SEG2_HDMICHARCLK0_CLOCK_CNTL,         "HDMICHARCLK0_CLOCK_CNTL" },
        { 2u, DCN41_SEG2_PHYASYMCLK_CLOCK_CNTL + 0u,      "PHYASYMCLK_CLOCK_CNTL" },
        { 2u, DCN41_SEG2_PHYASYMCLK_CLOCK_CNTL + 1u,      "PHYBSYMCLK_CLOCK_CNTL" },
        { 2u, DCN41_SEG2_PHYASYMCLK_CLOCK_CNTL + 2u,      "PHYCSYMCLK_CLOCK_CNTL" },
        { 2u, DCN41_SEG2_PHYASYMCLK_CLOCK_CNTL + 3u,      "PHYDSYMCLK_CLOCK_CNTL" },
        { 2u, DCN41_SEG2_HDMISTREAMCLK_CNTL,              "HDMISTREAMCLK_CNTL" },
        { 2u, DCN41_SEG2_DCCG_GATE_DISABLE_CNTL3,         "DCCG_GATE_DISABLE_CNTL3" },
        { 2u, DCN41_SEG2_HDMISTREAMCLK0_DTO_PARAM,        "HDMISTREAMCLK0_DTO_PARAM" },
        { 2u, DCN41_SEG2_PHY_MUX0_CONTROL + 0u * DCN41_SEG2_PHY_MUX_STRIDE, "PHY_MUX0_PHY_MUX_CONTROL" },
        { 2u, DCN41_SEG2_PHY_MUX0_CONTROL + 1u * DCN41_SEG2_PHY_MUX_STRIDE, "PHY_MUX1_PHY_MUX_CONTROL" },
        { 2u, DCN41_SEG2_PHY_MUX0_CONTROL + 2u * DCN41_SEG2_PHY_MUX_STRIDE, "PHY_MUX2_PHY_MUX_CONTROL" },
        { 2u, DCN41_SEG2_PHY_MUX0_CONTROL + 3u * DCN41_SEG2_PHY_MUX_STRIDE, "PHY_MUX3_PHY_MUX_CONTROL" },
        { 2u, DCN41_SEG2_OTG0_CONTROL + 0u * DCN41_SEG2_OTG_STRIDE, "OTG0_CONTROL" },
        { 2u, DCN41_SEG2_OTG0_CONTROL + 1u * DCN41_SEG2_OTG_STRIDE, "OTG1_CONTROL" },
        { 2u, DCN41_SEG2_OTG0_CONTROL + 2u * DCN41_SEG2_OTG_STRIDE, "OTG2_CONTROL" },
        { 2u, DCN41_SEG2_OTG0_CONTROL + 3u * DCN41_SEG2_OTG_STRIDE, "OTG3_CONTROL" },
        { 3u, DCN41_SEG3_HDMI_STREAM_ENC_CLOCK_CONTROL,   "HDMI_STREAM_ENC_CLOCK_CONTROL" },
        { 3u, DCN41_SEG3_HDMI_STREAM_ENC_INPUT_MUX_CTRL,  "HDMI_STREAM_ENC_INPUT_MUX_CONTROL" },
        { 3u, DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0,      "HDMI_STREAM_ENC_FIFO_CTRL0" },
        { 3u, DCN41_SEG3_HDMI_TB_ENC_CONTROL,             "HDMI_TB_ENC_CONTROL" },
        { 3u, DCN41_SEG3_HDMI_TB_ENC_PIXEL_FORMAT,        "HDMI_TB_ENC_PIXEL_FORMAT" },
        { 3u, DCN41_SEG3_HDMI_TB_ENC_PACKET_CONTROL,      "HDMI_TB_ENC_PACKET_CONTROL" },
        { 3u, DCN41_SEG3_HDMI_TB_ENC_VBI_PACKET_CONTROL1, "HDMI_TB_ENC_VBI_PACKET_CONTROL1" },
        { 3u, DCN41_SEG3_HDMI_TB_ENC_VBI_PACKET_CONTROL2, "HDMI_TB_ENC_VBI_PACKET_CONTROL2" },
        { 3u, DCN41_SEG3_HDMI_TB_ENC_GC_CONTROL,          "HDMI_TB_ENC_GC_CONTROL" },
        { 3u, DCN41_SEG3_HDMI_TB_ENC_GEN_PKT_CONTROL0,    "HDMI_TB_ENC_GEN_PKT_CONTROL0" },
        { 3u, DCN41_SEG3_HDMI_TB_ENC_GEN_PKT_CONTROL1,    "HDMI_TB_ENC_GEN_PKT_CONTROL1" },
        { 3u, DCN41_SEG3_HDMI_TB_ENC_GEN_PKT0_1_LINE + 0u, "HDMI_TB_ENC_GEN_PKT0_1_LINE" },
        { 3u, DCN41_SEG3_HDMI_TB_ENC_GEN_PKT0_1_LINE + 1u, "HDMI_TB_ENC_GEN_PKT2_3_LINE" },
        { 3u, DCN41_SEG3_HDMI_TB_ENC_GEN_PKT0_1_LINE + 2u, "HDMI_TB_ENC_GEN_PKT4_5_LINE" },
        { 3u, DCN41_SEG3_HDMI_TB_ENC_GEN_PKT0_1_LINE + 3u, "HDMI_TB_ENC_GEN_PKT6_7_LINE" },
        { 3u, DCN41_SEG3_HDMI_TB_ENC_GEN_PKT0_1_LINE + 4u, "HDMI_TB_ENC_GEN_PKT8_9_LINE" },
        { 3u, DCN41_SEG3_HDMI_TB_ENC_GEN_PKT0_1_LINE + 5u, "HDMI_TB_ENC_GEN_PKT10_11_LINE" },
        { 3u, DCN41_SEG3_HDMI_TB_ENC_GEN_PKT0_1_LINE + 6u, "HDMI_TB_ENC_GEN_PKT12_13_LINE" },
        { 3u, DCN41_SEG3_HDMI_TB_ENC_GEN_PKT0_1_LINE + 7u, "HDMI_TB_ENC_GEN_PKT14_LINE" },
        { 3u, DCN41_SEG3_HDMI_TB_ENC_DB_CONTROL,          "HDMI_TB_ENC_DB_CONTROL" },
        { 3u, DCN41_SEG3_HDMI_TB_ENC_MEM_CTRL,            "HDMI_TB_ENC_MEM_CTRL" },
        { 3u, DCN41_SEG3_HDMI_TB_ENC_H_ACTIVE_BLANK,      "HDMI_TB_ENC_H_ACTIVE_BLANK" },
        { 3u, DCN41_SEG3_HDMI_TB_ENC_HC_ACTIVE_BLANK,     "HDMI_TB_ENC_HC_ACTIVE_BLANK" },
        { 3u, DCN41_SEG3_HDMI_TB_ENC_MODE,                "HDMI_TB_ENC_MODE" },
        { 3u, DCN41_SEG3_VPG4_GEN_PKT_ACCESS_CTRL,        "VPG4_GEN_PKT_ACCESS_CTRL" },
        { 3u, DCN41_SEG3_VPG4_GEN_PKT_DATA,               "VPG4_GEN_PKT_DATA" },
        { 3u, DCN41_SEG3_VPG4_GSP_FRAME_UPDATE_CTRL,      "VPG4_GSP_FRAME_UPDATE_CTRL" },
        { 3u, DCN41_SEG3_VPG4_GSP_IMMED_UPDATE_CTRL,      "VPG4_GSP_IMMED_UPDATE_CTRL" },
        { 3u, DCN41_SEG3_VPG4_GENERIC_STATUS,             "VPG4_GENERIC_STATUS" },
        { 3u, DCN41_SEG3_VPG4_MEM_PWR,                    "VPG4_MEM_PWR" },
        { 3u, DCN41_SEG3_HDMI_LINK_ENC_CONTROL,           "HDMI_LINK_ENC_CONTROL" },
        { 3u, DCN41_SEG3_HDMI_LINK_ENC_CLK_CTRL,          "HDMI_LINK_ENC_CLK_CTRL" },
        { 3u, DCN41_SEG3_HDMI_FRL_ENC_CONFIG,             "HDMI_FRL_ENC_CONFIG" },
        { 3u, DCN41_SEG3_HDMI_FRL_ENC_CONFIG2,            "HDMI_FRL_ENC_CONFIG2" },
        { 3u, DCN41_SEG3_HDMI_FRL_ENC_MEM_CTRL,           "HDMI_FRL_ENC_MEM_CTRL" },
        { 3u, DCN41_SEG3_HPO_TOP_CLOCK_CONTROL,           "HPO_TOP_CLOCK_CONTROL" },
        { 3u, DCN41_SEG3_HPO_TOP_HW_CONTROL,              "HPO_TOP_HW_CONTROL" }
    };
    if (out_table != NULL) {
        *out_table = kRegs;
    }
    return sizeof(kRegs) / sizeof(kRegs[0]);
}

int dcn41_hpo_hdmi_enable_stream_clocks(const struct dcn41_hdmi_frl_io *io,
                                        uint32_t otg)
{
    int rc;

    if (!io_valid(io) || otg >= DCN41_HPO_HDMI_MAX_OTGS) {
        return DCN41_FRL_E_ARG;
    }

    rc = io_rmw(io, 1u, DCN41_SEG1_DCCG_GATE_DISABLE_CNTL5,
                DCN41_GATE5_DTBCLK_P_DIS(otg), DCN41_GATE5_DTBCLK_P_DIS(otg));
    if (rc != DCN41_FRL_OK) return rc;

    rc = io_rmw(io, 1u, DCN41_SEG1_DCCG_GATE_DISABLE_CNTL6,
                DCN41_GATE6_HDMISTREAMCLK0_ROOT_DIS, DCN41_GATE6_HDMISTREAMCLK0_ROOT_DIS);
    if (rc != DCN41_FRL_OK) return rc;

    rc = io_rmw(io, 2u, DCN41_SEG2_DCCG_GATE_DISABLE_CNTL3,
                DCN41_GATE3_HDMISTREAMCLK0_DIS, DCN41_GATE3_HDMISTREAMCLK0_DIS);
    if (rc != DCN41_FRL_OK) return rc;

    /* Route DTBCLK_P[otg] from live DPREFCLK (src=0, matching DP_DTO modulo) and enable. */
    rc = io_rmw(io, 1u, DCN41_SEG1_DTBCLK_P_CNTL,
                DCN41_DTBCLK_P_SRC_MASK(otg) | DCN41_DTBCLK_P_EN_MASK(otg),
                (DCN41_DTBCLK_P_SRC_DPREFCLK << DCN41_DTBCLK_P_SRC_SHIFT(otg)) |
                DCN41_DTBCLK_P_EN_MASK(otg));
    if (rc != DCN41_FRL_OK) return rc;

    /* Bypass HDMISTREAMCLK0 DTO (1:1 pass-through from DTBCLK_P[otg]) and enable. */
    rc = io_wr(io, 2u, DCN41_SEG2_HDMISTREAMCLK0_DTO_PARAM, 0u);
    if (rc != DCN41_FRL_OK) return rc;

    rc = io_rmw(io, 2u, DCN41_SEG2_HDMISTREAMCLK_CNTL,
                DCN41_HDMISTREAMCLK0_SRC_SEL_MASK | DCN41_HDMISTREAMCLK0_EN_MASK,
                (otg & 7u) | DCN41_HDMISTREAMCLK0_EN_MASK);
    if (rc != DCN41_FRL_OK) return rc;

    /* Ungate HPO TOP HDMI clocks (DISPCLK/SOCCLK/HDMISTREAMCLK/HDMICHARCLK) and enable HPO IO. */
    rc = io_rmw(io, 3u, DCN41_SEG3_HPO_TOP_CLOCK_CONTROL,
                DCN41_HPO_TOP_CLK_HDMI_UNMASK, DCN41_HPO_TOP_CLK_HDMI_UNMASK);
    if (rc != DCN41_FRL_OK) return rc;

    rc = io_rmw(io, 3u, DCN41_SEG3_HPO_TOP_HW_CONTROL,
                DCN41_HPO_TOP_HW_IO_EN_MASK, DCN41_HPO_TOP_HW_IO_EN_MASK);
    if (rc != DCN41_FRL_OK) return rc;

    /* Route OTG output mux to HPO (2 = HPO for both HPO DP and HPO HDMI FRL). */
    rc = io_rmw(io, 2u, DCN41_SEG2_OTG0_CONTROL + otg * DCN41_SEG2_OTG_STRIDE,
                DCN41_OTG_OUT_MUX_MASK,
                DCN41_OTG_OUT_MUX_HPO << DCN41_OTG_OUT_MUX_SHIFT);
    return rc;
}

int dcn41_hpo_hdmi_enable_char_clocks(const struct dcn41_hdmi_frl_io *io,
                                      uint32_t phy)
{
    int rc;

    if (!io_valid(io) || phy >= DCN41_HPO_HDMI_MAX_PHYS) {
        return DCN41_FRL_E_ARG;
    }

    rc = io_rmw(io, 1u, DCN41_SEG1_DCCG_GATE_DISABLE_CNTL4,
                DCN41_GATE4_HDMICHARCLK0_ROOT_DIS, DCN41_GATE4_HDMICHARCLK0_ROOT_DIS);
    if (rc != DCN41_FRL_OK) return rc;

    rc = io_rmw(io, 1u, DCN41_SEG1_DCCG_GATE_DISABLE_CNTL2,
                DCN41_GATE2_HDMICHARCLK0_DIS | DCN41_GATE2_PHYSYMCLK_ROOT_DIS(phy),
                DCN41_GATE2_HDMICHARCLK0_DIS | DCN41_GATE2_PHYSYMCLK_ROOT_DIS(phy));
    if (rc != DCN41_FRL_OK) return rc;

    /* Enable HDMICHARCLK0 from live PHY and switch PHY{A..D}SYMCLK to PHYD18CLK (FRL). */
    rc = io_rmw(io, 2u, DCN41_SEG2_HDMICHARCLK0_CLOCK_CNTL,
                DCN41_HDMICHARCLK0_SRC_SEL_MASK | DCN41_HDMICHARCLK0_EN_MASK,
                ((phy & 7u) << DCN41_HDMICHARCLK0_SRC_SEL_SHIFT) | DCN41_HDMICHARCLK0_EN_MASK);
    if (rc != DCN41_FRL_OK) return rc;

    rc = io_rmw(io, 2u, DCN41_SEG2_PHYASYMCLK_CLOCK_CNTL + phy,
                DCN41_PHYSYMCLK_SRC_SEL_MASK | DCN41_PHYSYMCLK_EN_MASK,
                (DCN41_PHYSYMCLK_SRC_PHYD18CLK << DCN41_PHYSYMCLK_SRC_SEL_SHIFT) |
                DCN41_PHYSYMCLK_EN_MASK);
    if (rc != DCN41_FRL_OK) return rc;

    /* Route PHY{phy} output mux to HPO HDMI FRL link encoder 0 (ENC_TYPE_SEL=1, HPO_HDMI_ENC_SEL=0). */
    rc = io_rmw(io, 2u, DCN41_SEG2_PHY_MUX0_CONTROL + phy * DCN41_SEG2_PHY_MUX_STRIDE,
                DCN41_PHY_MUX_ENC_TYPE_MASK | DCN41_PHY_MUX_HPO_HDMI_SEL_MASK,
                DCN41_PHY_MUX_ENC_TYPE_HDMI_FRL);
    return rc;
}

int dcn41_hpo_hdmi_disable_char_clocks(const struct dcn41_hdmi_frl_io *io,
                                       uint32_t phy)
{
    int rc;

    if (!io_valid(io) || phy >= DCN41_HPO_HDMI_MAX_PHYS) {
        return DCN41_FRL_E_ARG;
    }

    /* Restore PHY{phy} output mux back to DIO DIG (ENC_TYPE_SEL=0) before unmuxing char clocks. */
    rc = io_rmw(io, 2u, DCN41_SEG2_PHY_MUX0_CONTROL + phy * DCN41_SEG2_PHY_MUX_STRIDE,
                DCN41_PHY_MUX_ENC_TYPE_MASK | DCN41_PHY_MUX_HPO_HDMI_SEL_MASK,
                DCN41_PHY_MUX_ENC_TYPE_DIG);
    if (rc != DCN41_FRL_OK) return rc;

    rc = io_rmw(io, 2u, DCN41_SEG2_HDMICHARCLK0_CLOCK_CNTL,
                DCN41_HDMICHARCLK0_EN_MASK, 0u);
    if (rc != DCN41_FRL_OK) return rc;

    /* Return PHY{A..D}SYMCLK source to DIO SYMCLK (0) before disabling PHY. */
    rc = io_rmw(io, 2u, DCN41_SEG2_PHYASYMCLK_CLOCK_CNTL + phy,
                DCN41_PHYSYMCLK_SRC_SEL_MASK,
                DCN41_PHYSYMCLK_SRC_SYMCLK << DCN41_PHYSYMCLK_SRC_SEL_SHIFT);
    return rc;
}

int dcn41_hpo_hdmi_enable_clocks(const struct dcn41_hdmi_frl_io *io,
                                 uint32_t otg, uint32_t phy)
{
    int rc = dcn41_hpo_hdmi_enable_stream_clocks(io, otg);
    if (rc != DCN41_FRL_OK) return rc;
    return dcn41_hpo_hdmi_enable_char_clocks(io, phy);
}

int dcn41_hpo_hdmi_disable_clocks(const struct dcn41_hdmi_frl_io *io,
                                  uint32_t otg, uint32_t phy)
{
    int rc;

    if (!io_valid(io) || otg >= DCN41_HPO_HDMI_MAX_OTGS || phy >= DCN41_HPO_HDMI_MAX_PHYS) {
        return DCN41_FRL_E_ARG;
    }

    /* Restore OTG output mux back to DIO (0) without disturbing sibling HPO pipes. */
    rc = io_rmw(io, 2u, DCN41_SEG2_OTG0_CONTROL + otg * DCN41_SEG2_OTG_STRIDE,
                DCN41_OTG_OUT_MUX_MASK,
                DCN41_OTG_OUT_MUX_DIO << DCN41_OTG_OUT_MUX_SHIFT);
    if (rc != DCN41_FRL_OK) return rc;

    rc = io_rmw(io, 2u, DCN41_SEG2_HDMISTREAMCLK_CNTL,
                DCN41_HDMISTREAMCLK0_EN_MASK, 0u);
    if (rc != DCN41_FRL_OK) return rc;

    rc = io_rmw(io, 2u, DCN41_SEG2_HDMISTREAMCLK0_DTO_PARAM,
                DCN41_HDMISTREAMCLK0_DTO_EN_MASK, 0u);
    if (rc != DCN41_FRL_OK) return rc;

    return dcn41_hpo_hdmi_disable_char_clocks(io, phy);
}

int dcn41_hpo_hdmi_link_enable(const struct dcn41_hdmi_frl_io *io,
                               uint8_t rate_code, bool training_mode)
{
    struct dcn41_frl_rate_info rate;
    uint32_t cfg;
    int rc;

    if (!io_valid(io) || !dcn41_hdmi_frl_rate_info(rate_code, &rate)) {
        return DCN41_FRL_E_ARG;
    }

    rc = io_rmw(io, 3u, DCN41_SEG3_HDMI_LINK_ENC_CLK_CTRL,
                DCN41_HDMI_LE_CLK_EN_MASK, DCN41_HDMI_LE_CLK_EN_MASK);
    if (rc != DCN41_FRL_OK) return rc;

    rc = io_wait_mask(io, 3u, DCN41_SEG3_HDMI_LINK_ENC_CLK_CTRL,
                      DCN41_HDMI_LE_CLK_ON_CHARCLK_MASK,
                      DCN41_HDMI_LE_CLK_ON_CHARCLK_MASK,
                      DCN41_FRL_POLL_US, DCN41_FRL_POLL_ITERS);
    if (rc != DCN41_FRL_OK) {
        (void)io_rmw(io, 3u, DCN41_SEG3_HDMI_LINK_ENC_CLK_CTRL,
                     DCN41_HDMI_LE_CLK_EN_MASK, 0u);
        return rc;
    }

    /* Wake FRL meter-buffer SRAM before enabling encoder. */
    rc = io_rmw(io, 3u, DCN41_SEG3_HDMI_FRL_ENC_MEM_CTRL,
                DCN41_HDMI_FRL_MEM_PWR_DIS_MASK | DCN41_HDMI_FRL_MEM_PWR_FORCE_MASK,
                DCN41_HDMI_FRL_MEM_PWR_DIS_MASK);
    if (rc != DCN41_FRL_OK) return rc;

    rc = io_wait_mask(io, 3u, DCN41_SEG3_HDMI_FRL_ENC_MEM_CTRL,
                      DCN41_HDMI_FRL_MEM_PWR_STATE_MASK, 0u,
                      DCN41_FRL_POLL_US, DCN41_FRL_POLL_ITERS);
    if (rc != DCN41_FRL_OK) return rc;

    /* Pulse link encoder soft reset while disabled, configure FRL encoder, then enable. */
    rc = io_rmw(io, 3u, DCN41_SEG3_HDMI_LINK_ENC_CONTROL,
                DCN41_HDMI_LE_CTRL_ENABLE_MASK | DCN41_HDMI_LE_CTRL_SOFT_RESET_MASK,
                DCN41_HDMI_LE_CTRL_SOFT_RESET_MASK);
    if (rc != DCN41_FRL_OK) return rc;
    io->delay_us(io->cookie, 10u);
    rc = io_rmw(io, 3u, DCN41_SEG3_HDMI_LINK_ENC_CONTROL,
                DCN41_HDMI_LE_CTRL_SOFT_RESET_MASK, 0u);
    if (rc != DCN41_FRL_OK) return rc;

    cfg = (rate.lanes == 4u) ? DCN41_HDMI_FRL_CFG_LANE_COUNT_4_MASK : 0u;
    if (training_mode) {
        cfg |= DCN41_HDMI_FRL_CFG_TRAINING_EN_MASK;
    }
    rc = io_wr(io, 3u, DCN41_SEG3_HDMI_FRL_ENC_CONFIG, cfg);
    if (rc != DCN41_FRL_OK) return rc;

    rc = io_rmw(io, 3u, DCN41_SEG3_HDMI_LINK_ENC_CONTROL,
                DCN41_HDMI_LE_CTRL_ENABLE_MASK, DCN41_HDMI_LE_CTRL_ENABLE_MASK);
    return rc;
}

int dcn41_hpo_hdmi_link_set_training(const struct dcn41_hdmi_frl_io *io,
                                     uint8_t rate_code, bool training_enable,
                                     const uint8_t lane_ltp[4])
{
    struct dcn41_frl_rate_info rate;
    uint32_t clk_ctrl = 0u;
    uint32_t cfg = 0u;
    int rc;

    if (!io_valid(io) || !dcn41_hdmi_frl_rate_info(rate_code, &rate)) {
        return DCN41_FRL_E_ARG;
    }
    if (training_enable && lane_ltp != NULL) {
        for (uint32_t l = 0u; l < (uint32_t)rate.lanes; ++l) {
            if (lane_ltp[l] > 8u) {
                return DCN41_FRL_E_ARG;
            }
        }
    }

    rc = io_rd(io, 3u, DCN41_SEG3_HDMI_LINK_ENC_CLK_CTRL, &clk_ctrl);
    if (rc != DCN41_FRL_OK) return rc;
    if ((clk_ctrl & DCN41_HDMI_LE_CLK_ON_CHARCLK_MASK) == 0u) {
        return DCN41_FRL_E_IO;
    }

    rc = io_rd(io, 3u, DCN41_SEG3_HDMI_FRL_ENC_CONFIG, &cfg);
    if (rc != DCN41_FRL_OK) return rc;

    cfg &= ~(DCN41_HDMI_FRL_CFG_LANE_COUNT_4_MASK | DCN41_HDMI_FRL_CFG_TRAINING_EN_MASK);
    if (rate.lanes == 4u) {
        cfg |= DCN41_HDMI_FRL_CFG_LANE_COUNT_4_MASK;
    }
    if (training_enable) {
        cfg |= DCN41_HDMI_FRL_CFG_TRAINING_EN_MASK;
        if (lane_ltp != NULL) {
            /* Hardware LANE{0..3}_TRAINING_PATTERN encodes LTP1..LTP8 as 0-based 0..7,
             * whereas SCDC Ln_LTP_req is 1-based 1..8 (0 = lane passed, preserve current LTP). */
            for (uint32_t l = 0u; l < (uint32_t)rate.lanes; ++l) {
                if (lane_ltp[l] >= 1u) {
                    cfg &= ~DCN41_HDMI_FRL_CFG_LANE_LTP_MASK(l);
                    cfg |= ((uint32_t)(lane_ltp[l] - 1u)) << DCN41_HDMI_FRL_CFG_LANE_LTP_SHIFT(l);
                }
            }
        }
    }
    return io_wr(io, 3u, DCN41_SEG3_HDMI_FRL_ENC_CONFIG, cfg);
}

int dcn41_hpo_hdmi_link_disable(const struct dcn41_hdmi_frl_io *io)
{
    uint32_t clk_ctrl = 0u;
    int rc;

    if (!io_valid(io)) {
        return DCN41_FRL_E_ARG;
    }

    /* Guard Seg3 FRL registers against unclocked MMIO when charclk is already gated off. */
    rc = io_rd(io, 3u, DCN41_SEG3_HDMI_LINK_ENC_CLK_CTRL, &clk_ctrl);
    if (rc != DCN41_FRL_OK) return rc;
    if ((clk_ctrl & (DCN41_HDMI_LE_CLK_EN_MASK | DCN41_HDMI_LE_CLK_ON_CHARCLK_MASK)) == 0u) {
        return DCN41_FRL_OK;
    }

    if ((clk_ctrl & DCN41_HDMI_LE_CLK_ON_CHARCLK_MASK) != 0u) {
        rc = io_wr(io, 3u, DCN41_SEG3_HDMI_FRL_ENC_CONFIG, DCN41_HDMI_FRL_CFG_TRAINING_EN_MASK);
        if (rc != DCN41_FRL_OK) return rc;

        rc = io_rmw(io, 3u, DCN41_SEG3_HDMI_LINK_ENC_CONTROL,
                    DCN41_HDMI_LE_CTRL_ENABLE_MASK, 0u);
        if (rc != DCN41_FRL_OK) return rc;

        rc = io_rmw(io, 3u, DCN41_SEG3_HDMI_FRL_ENC_CONFIG2,
                    DCN41_HDMI_FRL_CFG2_RC_COMPRESS_DIS_MASK, 0u);
        if (rc != DCN41_FRL_OK) return rc;
    }

    rc = io_rmw(io, 3u, DCN41_SEG3_HDMI_LINK_ENC_CLK_CTRL,
                DCN41_HDMI_LE_CLK_EN_MASK, 0u);
    return rc;
}

int dcn41_hpo_hdmi_stream_configure(const struct dcn41_hdmi_frl_io *io,
                                    const struct dcn41_hpo_hdmi_stream_cfg *cfg)
{
    uint32_t pf = 0u;
    uint32_t depth_code = 0u;
    uint32_t h_ab;
    uint32_t hc_ab;
    int rc;

    if (!io_valid(io) || cfg == NULL ||
        cfg->otg >= DCN41_HPO_HDMI_MAX_OTGS || cfg->phy >= DCN41_HPO_HDMI_MAX_PHYS ||
        cfg->tb.status != DCN41_FRL_OK ||
        (cfg->bpc != 8u && cfg->bpc != 10u && cfg->bpc != 12u) ||
        cfg->pixel_encoding > DCN41_FRL_ENC_YCBCR420) {
        return DCN41_FRL_E_ARG;
    }

    rc = io_rmw(io, 3u, DCN41_SEG3_HDMI_STREAM_ENC_CLOCK_CONTROL,
                DCN41_HDMI_SE_CLK_EN_MASK, DCN41_HDMI_SE_CLK_EN_MASK);
    if (rc != DCN41_FRL_OK) return rc;

    rc = io_wait_mask(io, 3u, DCN41_SEG3_HDMI_STREAM_ENC_CLOCK_CONTROL,
                      DCN41_HDMI_SE_CLK_ON_DISPCLK_MASK | DCN41_HDMI_SE_CLK_ON_HDMISTREAMCLK_MASK,
                      DCN41_HDMI_SE_CLK_ON_DISPCLK_MASK | DCN41_HDMI_SE_CLK_ON_HDMISTREAMCLK_MASK,
                      DCN41_FRL_POLL_US, DCN41_FRL_POLL_ITERS);
    if (rc != DCN41_FRL_OK) return rc;

    rc = io_rmw(io, 3u, DCN41_SEG3_HDMI_STREAM_ENC_INPUT_MUX_CTRL,
                DCN41_HDMI_SE_INPUT_MUX_SRC_MASK, cfg->otg & 7u);
    if (rc != DCN41_FRL_OK) return rc;

    /* Wake Tri-Byte borrow-buffer SRAM. */
    rc = io_rmw(io, 3u, DCN41_SEG3_HDMI_TB_ENC_MEM_CTRL,
                DCN41_HDMI_TB_MEM_PWR_DIS_MASK | DCN41_HDMI_TB_MEM_PWR_FORCE_MASK,
                DCN41_HDMI_TB_MEM_PWR_DIS_MASK);
    if (rc != DCN41_FRL_OK) return rc;

    rc = io_wait_mask(io, 3u, DCN41_SEG3_HDMI_TB_ENC_MEM_CTRL,
                      DCN41_HDMI_TB_MEM_PWR_STATE_MASK, 0u,
                      DCN41_FRL_POLL_US, DCN41_FRL_POLL_ITERS);
    if (rc != DCN41_FRL_OK) return rc;

    /* Reset Tri-Byte encoder cleanly while disabled. */
    rc = io_wr(io, 3u, DCN41_SEG3_HDMI_TB_ENC_CONTROL, DCN41_HDMI_TB_CTRL_RESET_MASK);
    if (rc != DCN41_FRL_OK) return rc;

    rc = io_wait_mask(io, 3u, DCN41_SEG3_HDMI_TB_ENC_CONTROL,
                      DCN41_HDMI_TB_CTRL_RESET_DONE_MASK, DCN41_HDMI_TB_CTRL_RESET_DONE_MASK,
                      DCN41_FRL_POLL_US, DCN41_FRL_POLL_ITERS);
    if (rc != DCN41_FRL_OK) return rc;

    rc = io_wr(io, 3u, DCN41_SEG3_HDMI_TB_ENC_CONTROL, 0u);
    if (rc != DCN41_FRL_OK) return rc;

    /* Disable TB double-buffering during initial setup so attributes latch immediately. */
    rc = io_rmw(io, 3u, DCN41_SEG3_HDMI_TB_ENC_DB_CONTROL,
                DCN41_HDMI_TB_DB_DISABLE_MASK, DCN41_HDMI_TB_DB_DISABLE_MASK);
    if (rc != DCN41_FRL_OK) return rc;

    /* Assert AVMUTE during setup; caller clears after link/stream stabilizes. */
    rc = io_wr(io, 3u, DCN41_SEG3_HDMI_TB_ENC_GC_CONTROL,
               DCN41_HDMI_TB_GC_AVMUTE_MASK | DCN41_HDMI_TB_GC_AVMUTE_CONT_MASK);
    if (rc != DCN41_FRL_OK) return rc;

    h_ab = (cfg->tb.h_active & DCN41_HDMI_TB_H_ACTIVE_MASK) |
           ((cfg->tb.h_blank & 0x7FFFu) << DCN41_HDMI_TB_H_BLANK_SHIFT);
    rc = io_wr(io, 3u, DCN41_SEG3_HDMI_TB_ENC_H_ACTIVE_BLANK, h_ab);
    if (rc != DCN41_FRL_OK) return rc;

    if (cfg->compressed != 0u) {
        hc_ab = (cfg->tb.hc_active_target & DCN41_HDMI_TB_H_ACTIVE_MASK) |
                ((cfg->tb.hc_blank_target & 0x7FFFu) << DCN41_HDMI_TB_H_BLANK_SHIFT);
    } else {
        hc_ab = 0u;
    }
    rc = io_wr(io, 3u, DCN41_SEG3_HDMI_TB_ENC_HC_ACTIVE_BLANK, hc_ab);
    if (rc != DCN41_FRL_OK) return rc;

    rc = io_wr(io, 3u, DCN41_SEG3_HDMI_TB_ENC_MODE,
               ((uint32_t)cfg->tb.borrow_mode) & DCN41_HDMI_TB_MODE_BORROW_MASK);
    if (rc != DCN41_FRL_OK) return rc;

    rc = io_rmw(io, 3u, DCN41_SEG3_HDMI_TB_ENC_PACKET_CONTROL,
                DCN41_HDMI_TB_PKT_MAX_PER_LINE_MASK,
                cfg->tb.audio_packets_line & DCN41_HDMI_TB_PKT_MAX_PER_LINE_MASK);
    if (rc != DCN41_FRL_OK) return rc;

    if (cfg->bpc == 10u) {
        depth_code = 1u;
    } else if (cfg->bpc == 12u) {
        depth_code = 2u;
    }
    if (cfg->compressed == 0u && cfg->bpc > 8u && cfg->pixel_encoding != DCN41_FRL_ENC_YCBCR422) {
        pf |= DCN41_HDMI_TB_PF_DEEP_COLOR_EN_MASK;
        pf |= (depth_code << DCN41_HDMI_TB_PF_DEEP_COLOR_DEPTH_SHIFT) &
              DCN41_HDMI_TB_PF_DEEP_COLOR_DEPTH_MASK;
    }
    {
        uint32_t hw_enc = 0u;
        if (cfg->pixel_encoding == DCN41_FRL_ENC_YCBCR422) {
            hw_enc = 1u;
        } else if (cfg->pixel_encoding == DCN41_FRL_ENC_YCBCR420) {
            hw_enc = 2u;
        }
        pf |= (hw_enc << DCN41_HDMI_TB_PF_PIXEL_ENC_SHIFT) & DCN41_HDMI_TB_PF_PIXEL_ENC_MASK;
    }
    if (cfg->compressed != 0u) {
        const uint32_t dsc_mode =
            (cfg->pixel_encoding == DCN41_FRL_ENC_YCBCR420 ||
             cfg->pixel_encoding == DCN41_FRL_ENC_YCBCR422) ? 2u : 1u;
        pf |= (dsc_mode << DCN41_HDMI_TB_PF_DSC_MODE_SHIFT) & DCN41_HDMI_TB_PF_DSC_MODE_MASK;
    }
    rc = io_wr(io, 3u, DCN41_SEG3_HDMI_TB_ENC_PIXEL_FORMAT, pf);
    if (rc != DCN41_FRL_OK) return rc;

    /* Enable continuous General Control Packets (color depth + AVMUTE) and disable ACP. */
    rc = io_rmw(io, 3u, DCN41_SEG3_HDMI_TB_ENC_VBI_PACKET_CONTROL1,
                DCN41_HDMI_TB_VBI1_GC_SEND_MASK | DCN41_HDMI_TB_VBI1_GC_CONT_MASK |
                DCN41_HDMI_TB_VBI1_ACP_SEND_MASK,
                DCN41_HDMI_TB_VBI1_GC_SEND_MASK | DCN41_HDMI_TB_VBI1_GC_CONT_MASK);
    return rc;
}

int dcn41_hpo_hdmi_stream_set_avmute(const struct dcn41_hdmi_frl_io *io, bool mute)
{
    uint32_t val;

    if (!io_valid(io)) {
        return DCN41_FRL_E_ARG;
    }
    val = mute ? (DCN41_HDMI_TB_GC_AVMUTE_MASK | DCN41_HDMI_TB_GC_AVMUTE_CONT_MASK) : 0u;
    return io_wr(io, 3u, DCN41_SEG3_HDMI_TB_ENC_GC_CONTROL, val);
}

int dcn41_hpo_hdmi_stream_enable(const struct dcn41_hdmi_frl_io *io,
                                 const struct dcn41_hpo_hdmi_stream_cfg *cfg)
{
    uint32_t fifo_fmt = 0u;
    int rc;

    if (!io_valid(io) || cfg == NULL || cfg->tb.status != DCN41_FRL_OK) {
        return DCN41_FRL_E_ARG;
    }

    if (cfg->compressed != 0u) {
        fifo_fmt |= DCN41_HDMI_SE_FIFO_ENC_TYPE_MASK;
        if (cfg->pixel_encoding == DCN41_FRL_ENC_YCBCR420 ||
            cfg->pixel_encoding == DCN41_FRL_ENC_YCBCR422) {
            fifo_fmt |= DCN41_HDMI_SE_FIFO_COMP_FMT_MASK;
        }
    } else if (cfg->pixel_encoding == DCN41_FRL_ENC_YCBCR420) {
        fifo_fmt |= DCN41_HDMI_SE_FIFO_UNCOMP_FMT_MASK;
    }

    /* Disable FIFO, pulse CRA FIFO reset (wait RESET_DONE 1 -> 0), then enable TB and FIFO. */
    rc = io_wr(io, 3u, DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0, fifo_fmt);
    if (rc != DCN41_FRL_OK) return rc;

    rc = io_wr(io, 3u, DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0,
               fifo_fmt | DCN41_HDMI_SE_FIFO_RESET_MASK);
    if (rc != DCN41_FRL_OK) return rc;

    rc = io_wait_mask(io, 3u, DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0,
                      DCN41_HDMI_SE_FIFO_RESET_DONE_MASK, DCN41_HDMI_SE_FIFO_RESET_DONE_MASK,
                      DCN41_FRL_POLL_US, DCN41_FRL_POLL_ITERS);
    if (rc != DCN41_FRL_OK) return rc;

    rc = io_wr(io, 3u, DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0, fifo_fmt);
    if (rc != DCN41_FRL_OK) return rc;

    rc = io_wait_mask(io, 3u, DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0,
                      DCN41_HDMI_SE_FIFO_RESET_DONE_MASK, 0u,
                      DCN41_FRL_POLL_US, DCN41_FRL_POLL_ITERS);
    if (rc != DCN41_FRL_OK) return rc;

    rc = io_rmw(io, 3u, DCN41_SEG3_HDMI_TB_ENC_CONTROL,
                DCN41_HDMI_TB_CTRL_EN_MASK, DCN41_HDMI_TB_CTRL_EN_MASK);
    if (rc != DCN41_FRL_OK) return rc;

    rc = io_wr(io, 3u, DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0,
               fifo_fmt | DCN41_HDMI_SE_FIFO_ENABLE_MASK);
    return rc;
}

int dcn41_hpo_hdmi_stream_disable(const struct dcn41_hdmi_frl_io *io, uint32_t otg)
{
    uint32_t clk_ctrl = 0u;
    int rc;

    if (!io_valid(io) || otg >= DCN41_HPO_HDMI_MAX_OTGS) {
        return DCN41_FRL_E_ARG;
    }

    /* Guard Seg3 stream/TB registers against unclocked MMIO when stream clock is already off. */
    rc = io_rd(io, 3u, DCN41_SEG3_HDMI_STREAM_ENC_CLOCK_CONTROL, &clk_ctrl);
    if (rc != DCN41_FRL_OK) return rc;
    if ((clk_ctrl & (DCN41_HDMI_SE_CLK_EN_MASK |
                     DCN41_HDMI_SE_CLK_ON_DISPCLK_MASK |
                     DCN41_HDMI_SE_CLK_ON_HDMISTREAMCLK_MASK)) == 0u) {
        return DCN41_FRL_OK;
    }

    if ((clk_ctrl & DCN41_HDMI_SE_CLK_ON_DISPCLK_MASK) != 0u) {
        (void)dcn41_hpo_hdmi_stream_set_avmute(io, true);

        /* Stop the FIFO before the encoder that drains it, or it overflows. */
        rc = io_rmw(io, 3u, DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0,
                    DCN41_HDMI_SE_FIFO_ENABLE_MASK, 0u);
        if (rc != DCN41_FRL_OK) return rc;

        rc = io_rmw(io, 3u, DCN41_SEG3_HDMI_TB_ENC_CONTROL,
                    DCN41_HDMI_TB_CTRL_EN_MASK, 0u);
        if (rc != DCN41_FRL_OK) return rc;
    }

    rc = io_rmw(io, 3u, DCN41_SEG3_HDMI_STREAM_ENC_CLOCK_CONTROL,
                DCN41_HDMI_SE_CLK_EN_MASK, 0u);
    return rc;
}

int dcn41_hpo_hdmi_upload_vpg4_packet_ex(const struct dcn41_hdmi_frl_io *io,
                                         uint32_t slot,
                                         const uint8_t pkt[DCN41_HPO_HDMI_PACKET_BYTES],
                                         uint32_t line_num,
                                         bool is_emp,
                                         bool continuous,
                                         bool frame_update)
{
    uint32_t words[DCN41_HPO_HDMI_PACKET_DWORDS];
    uint32_t line_reg;
    uint32_t half_shift;
    uint32_t half_mask;
    uint32_t half_val;
    uint32_t ctrl_reg;
    uint32_t nibble_shift;
    uint32_t nibble_val;
    int rc;

    if (!io_valid(io) || pkt == NULL ||
        slot >= DCN41_HPO_HDMI_VPG4_SLOTS || line_num > 0x7FFFu) {
        return DCN41_FRL_E_ARG;
    }

    /* Wake VPG4 GSP SRAM. */
    rc = io_rmw(io, 3u, DCN41_SEG3_VPG4_MEM_PWR,
                DCN41_VPG4_MEM_LIGHT_SLEEP_DIS_MASK | DCN41_VPG4_MEM_LIGHT_SLEEP_FORCE_MASK,
                DCN41_VPG4_MEM_LIGHT_SLEEP_DIS_MASK);
    if (rc != DCN41_FRL_OK) return rc;

    rc = io_wait_mask(io, 3u, DCN41_SEG3_VPG4_MEM_PWR,
                      DCN41_VPG4_MEM_PWR_STATE_MASK, 0u,
                      DCN41_FRL_POLL_US, DCN41_FRL_POLL_ITERS);
    if (rc != DCN41_FRL_OK) return rc;

    for (uint32_t dw = 0u; dw < DCN41_HPO_HDMI_PACKET_DWORDS; ++dw) {
        const uint8_t *s = pkt + dw * 4u;
        words[dw] = (uint32_t)s[0] | ((uint32_t)s[1] << 8) |
                    ((uint32_t)s[2] << 16) | ((uint32_t)s[3] << 24);
    }

    /* Write 9 dwords into VPG4 slot (retry once if hardware reports write conflict). */
    for (uint32_t attempt = 0u; attempt < 2u; ++attempt) {
        uint32_t st = 0u;
        rc = io_wr(io, 3u, DCN41_SEG3_VPG4_GENERIC_STATUS, DCN41_VPG4_STATUS_CONFLICT_CLR_MASK);
        if (rc != DCN41_FRL_OK) return rc;

        rc = io_wr(io, 3u, DCN41_SEG3_VPG4_GEN_PKT_ACCESS_CTRL,
                   (slot * DCN41_HPO_HDMI_PACKET_DWORDS) & 0xFFu);
        if (rc != DCN41_FRL_OK) return rc;

        for (uint32_t dw = 0u; dw < DCN41_HPO_HDMI_PACKET_DWORDS; ++dw) {
            rc = io_wr(io, 3u, DCN41_SEG3_VPG4_GEN_PKT_DATA, words[dw]);
            if (rc != DCN41_FRL_OK) return rc;
        }

        rc = io_rd(io, 3u, DCN41_SEG3_VPG4_GENERIC_STATUS, &st);
        if (rc != DCN41_FRL_OK) return rc;
        if ((st & DCN41_VPG4_STATUS_CONFLICT_MASK) == 0u) {
            break;
        }
        if (attempt == 1u) {
            return DCN41_FRL_E_IO;
        }
    }

    rc = io_wr(io, 3u,
               frame_update ? DCN41_SEG3_VPG4_GSP_FRAME_UPDATE_CTRL
                            : DCN41_SEG3_VPG4_GSP_IMMED_UPDATE_CTRL,
               1u << slot);
    if (rc != DCN41_FRL_OK) return rc;

    /* Program transmission line number and EMP flag in HDMI_TB_ENC_GEN_PKT*_LINE. */
    line_reg = DCN41_SEG3_HDMI_TB_ENC_GEN_PKT0_1_LINE + (slot / 2u);
    half_shift = (slot & 1u) * 16u;
    half_mask = 0xFFFFu << half_shift;
    half_val = ((line_num & 0x7FFFu) | (is_emp ? 0x8000u : 0u)) << half_shift;
    rc = io_rmw(io, 3u, line_reg, half_mask, half_val);
    if (rc != DCN41_FRL_OK) return rc;

    /* Enable slot in HDMI_TB_ENC_GEN_PKT_CONTROL0 (slots 0..7) or CONTROL1 (slots 8..14). */
    ctrl_reg = (slot < 8u) ? DCN41_SEG3_HDMI_TB_ENC_GEN_PKT_CONTROL0
                           : DCN41_SEG3_HDMI_TB_ENC_GEN_PKT_CONTROL1;
    nibble_shift = (slot & 7u) * 4u;
    nibble_val = (1u | (continuous ? 2u : 0u)) << nibble_shift;
    rc = io_rmw(io, 3u, ctrl_reg, 0x0Fu << nibble_shift, nibble_val);
    return rc;
}

int dcn41_hpo_hdmi_upload_vpg4_packet(const struct dcn41_hdmi_frl_io *io,
                                      uint32_t slot,
                                      const uint8_t pkt[DCN41_HPO_HDMI_PACKET_BYTES],
                                      uint32_t line_num,
                                      bool is_emp,
                                      bool continuous)
{
    return dcn41_hpo_hdmi_upload_vpg4_packet_ex(io, slot, pkt, line_num, is_emp, continuous, false);
}

int dcn41_hpo_hdmi_disable_vpg4_slot(const struct dcn41_hdmi_frl_io *io, uint32_t slot)
{
    uint32_t ctrl_reg;
    uint32_t nibble_shift;

    if (!io_valid(io) || slot >= DCN41_HPO_HDMI_VPG4_SLOTS) {
        return DCN41_FRL_E_ARG;
    }
    ctrl_reg = (slot < 8u) ? DCN41_SEG3_HDMI_TB_ENC_GEN_PKT_CONTROL0
                           : DCN41_SEG3_HDMI_TB_ENC_GEN_PKT_CONTROL1;
    nibble_shift = (slot & 7u) * 4u;
    return io_rmw(io, 3u, ctrl_reg, 0x0Fu << nibble_shift, 0u);
}
