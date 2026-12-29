#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <vulkan/vulkan.h>

typedef bool (*garnet_vt_sample_reader)(const void *sample, size_t offset, void *output, size_t length);

size_t garnet_vt_h26x_max_packed_bytes(size_t sampleBytes, uint32_t lengthBytes, VkDeviceSize alignment);
bool garnet_vt_nal_sample_mutates_dpb(uint32_t codec, uint32_t lengthBytes, garnet_vt_sample_reader readSample,
                                      const void *sample, size_t sampleBytes);
/* True when every base-layer HEVC picture NAL of the sample is RASL. Such a picture may refer to frames
 * before its CRA picture, which do not exist when decoding starts at that CRA. */
bool garnet_vt_nal_sample_is_rasl(uint32_t lengthBytes, garnet_vt_sample_reader readSample,
                                  const void *sample, size_t sampleBytes);
bool garnet_vt_annexb_mutates_dpb(uint32_t codec, const uint8_t *data, size_t bytes, uint32_t nalLengthSize);
VkResult garnet_vt_pack_nal_sample(uint32_t codec, uint32_t lengthBytes, garnet_vt_sample_reader readSample, const void *sample,
                                   size_t sampleBytes, uint8_t *bitstream, size_t capacity,
                                   uint32_t *sliceOffsets, uint32_t maxSlices, size_t *bytesWritten,
                                   uint32_t *sliceCount);
VkResult garnet_vt_pack_encoded_nals(uint32_t codec, const uint8_t *annex, size_t annexBytes,
                                     uint8_t *sample, size_t capacity, size_t *bytesWritten);
