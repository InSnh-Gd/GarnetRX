#pragma once

/*
 * Automatic level selection for the encoders: the lowest level whose picture size, sample rate, bitrate and decoded
 * picture buffer limits hold the stream, from H.264 Table A-1, H.265 Tables A.8 and A.9 and AV1 Annex A.3. The
 * encoders write Main tier only, so the Main tier bitrate limits apply. An unknown frame rate or a stream beyond the
 * device limit gets the device maximum. An unknown bitrate (constant QP) does not constrain the choice.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <vk_video/vulkan_video_codec_av1std.h>
#include <vk_video/vulkan_video_codec_h264std.h>
#include <vk_video/vulkan_video_codec_h265std.h>

struct garnet_vt_level_need {
    uint32_t width, height;
    uint32_t fpsNumerator, fpsDenominator; /* 0 when the frame rate is unknown. */
    uint64_t bitrate;                      /* Peak bits per second, 0 when there is no target. */
    uint32_t dpbFrames;                    /* H.264: reference frames. H.265: DPB size. Unused by AV1. */
    uint32_t bFrames;                      /* AV1: each hidden anchor adds one frame header per group. */
};

/* True when samples per frame times the frame rate stays within limit per second. */
static inline bool garnet_vt_level_rate_fits(uint64_t samples, const struct garnet_vt_level_need *need,
                                             uint64_t limit) {
    return (__uint128_t)samples * need->fpsNumerator <= (__uint128_t)limit * need->fpsDenominator;
}

static inline StdVideoH264LevelIdc garnet_vt_h264_auto_level(const struct garnet_vt_level_need *need, bool highProfile,
                                                             StdVideoH264LevelIdc maximum) {
    /* Indexed by StdVideoH264LevelIdc: MaxMBPS, MaxFS, MaxDpbMbs, MaxBR. */
    static const uint32_t limits[][4] = {
        {1485, 99, 396, 64},                  {3000, 396, 900, 192},
        {6000, 396, 2376, 384},               {11880, 396, 2376, 768},
        {11880, 396, 2376, 2000},             {19800, 792, 4752, 4000},
        {20250, 1620, 8100, 4000},            {40500, 1620, 8100, 10000},
        {108000, 3600, 18000, 14000},         {216000, 5120, 20480, 20000},
        {245760, 8192, 32768, 20000},         {245760, 8192, 32768, 50000},
        {522240, 8704, 34816, 50000},         {589824, 22080, 110400, 135000},
        {983040, 36864, 184320, 240000},      {2073600, 36864, 184320, 240000},
        {4177920, 139264, 696320, 240000},    {8355840, 139264, 696320, 480000},
        {16711680, 139264, 696320, 800000},
    };
    if (!need->fpsNumerator || !need->fpsDenominator) return maximum;
    const uint64_t widthMbs = (need->width + 15u) / 16u, heightMbs = (need->height + 15u) / 16u;
    const uint64_t frameMbs = widthMbs * heightMbs;
    const uint64_t bitrateFactor = highProfile ? 1250u : 1000u;
    for (size_t level = 0; level < sizeof(limits) / sizeof(limits[0]) && level < (size_t)maximum; ++level) {
        const uint64_t maxFs = limits[level][1];
        if (frameMbs <= maxFs && widthMbs * widthMbs <= maxFs * 8u && heightMbs * heightMbs <= maxFs * 8u &&
            frameMbs * need->dpbFrames <= limits[level][2] &&
            garnet_vt_level_rate_fits(frameMbs, need, limits[level][0]) &&
            need->bitrate <= (uint64_t)limits[level][3] * bitrateFactor)
            return (StdVideoH264LevelIdc)level;
    }
    return maximum;
}

static inline StdVideoH265LevelIdc garnet_vt_h265_auto_level(const struct garnet_vt_level_need *need,
                                                             StdVideoH265LevelIdc maximum) {
    /* Indexed by StdVideoH265LevelIdc: MaxLumaPs, MaxLumaSr, Main tier MaxBR in kbit/s. */
    static const uint64_t limits[][3] = {
        {36864, 552960, 128},              {122880, 3686400, 1500},
        {245760, 7372800, 3000},           {552960, 16588800, 6000},
        {983040, 33177600, 10000},         {2228224, 66846720, 12000},
        {2228224, 133693440, 20000},       {8912896, 267386880, 25000},
        {8912896, 534773760, 40000},       {8912896, 1069547520, 60000},
        {35651584, 1069547520, 60000},     {35651584, 2139095040, 120000},
        {35651584, 4278190080, 240000},
    };
    if (!need->fpsNumerator || !need->fpsDenominator) return maximum;
    const uint64_t width = need->width, height = need->height, samples = width * height;
    for (size_t level = 0; level < sizeof(limits) / sizeof(limits[0]) && level < (size_t)maximum; ++level) {
        const uint64_t maxPs = limits[level][0];
        /* A.4.2: smaller pictures may use a deeper buffer than the base six. */
        const uint32_t maxDpb = samples <= maxPs / 4u ? 16u : samples <= maxPs / 2u ? 12u
                              : samples <= 3u * maxPs / 4u ? 8u : 6u;
        if (samples <= maxPs && width * width <= maxPs * 8u && height * height <= maxPs * 8u &&
            need->dpbFrames <= maxDpb && garnet_vt_level_rate_fits(samples, need, limits[level][1]) &&
            need->bitrate <= limits[level][2] * 1000u)
            return (StdVideoH265LevelIdc)level;
    }
    return maximum;
}

static inline StdVideoAV1Level garnet_vt_av1_auto_level(const struct garnet_vt_level_need *need,
                                                        StdVideoAV1Level maximum) {
    static const struct {
        StdVideoAV1Level level;
        uint32_t picSize, width, height;
        uint64_t displayRate;
        uint32_t headerRate, mainKbps;
    } limits[] = {
        {STD_VIDEO_AV1_LEVEL_2_0, 147456, 2048, 1152, 4423680, 150, 1500},
        {STD_VIDEO_AV1_LEVEL_2_1, 278784, 2816, 1584, 8363520, 150, 3000},
        {STD_VIDEO_AV1_LEVEL_3_0, 665856, 4352, 2448, 19975680, 150, 6000},
        {STD_VIDEO_AV1_LEVEL_3_1, 1065024, 5504, 3096, 31950720, 150, 10000},
        {STD_VIDEO_AV1_LEVEL_4_0, 2359296, 6144, 3456, 70778880, 300, 12000},
        {STD_VIDEO_AV1_LEVEL_4_1, 2359296, 6144, 3456, 141557760, 300, 20000},
        {STD_VIDEO_AV1_LEVEL_5_0, 8912896, 8192, 4352, 267386880, 300, 30000},
        {STD_VIDEO_AV1_LEVEL_5_1, 8912896, 8192, 4352, 534773760, 300, 40000},
        {STD_VIDEO_AV1_LEVEL_5_2, 8912896, 8192, 4352, 1069547520, 300, 60000},
        {STD_VIDEO_AV1_LEVEL_6_0, 35651584, 16384, 8704, 1069547520, 300, 60000},
        {STD_VIDEO_AV1_LEVEL_6_1, 35651584, 16384, 8704, 2139095040, 300, 100000},
        {STD_VIDEO_AV1_LEVEL_6_2, 35651584, 16384, 8704, 4278190080, 300, 160000},
    };
    if (!need->fpsNumerator || !need->fpsDenominator) return maximum;
    const uint64_t samples = (uint64_t)need->width * need->height;
    const uint64_t headersPerGroup = need->bFrames ? need->bFrames + 2u : 1u;
    const uint64_t framesPerGroup = need->bFrames ? need->bFrames + 1u : 1u;
    for (size_t i = 0; i < sizeof(limits) / sizeof(limits[0]) && limits[i].level < maximum; ++i) {
        if (samples <= limits[i].picSize && need->width <= limits[i].width && need->height <= limits[i].height &&
            garnet_vt_level_rate_fits(samples, need, limits[i].displayRate) &&
            garnet_vt_level_rate_fits(headersPerGroup, need, (uint64_t)limits[i].headerRate * framesPerGroup) &&
            need->bitrate <= (uint64_t)limits[i].mainKbps * 1000u)
            return limits[i].level;
    }
    return maximum;
}
