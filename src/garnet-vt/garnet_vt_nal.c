#include "garnet_vt_nal.h"

#include <string.h>

size_t garnet_vt_h26x_max_packed_bytes(size_t sampleBytes, uint32_t lengthBytes, VkDeviceSize alignment) {
    if (!sampleBytes) return 0;
    size_t extra = 0;
    if (lengthBytes == 1u) {
        const size_t nals = sampleBytes / 2u + (sampleBytes & 1u);
        extra = nals <= SIZE_MAX / 3u ? nals * 3u : SIZE_MAX;
    } else if (lengthBytes == 2u) {
        const size_t nals = sampleBytes / 3u + ((sampleBytes % 3u) != 0u);
        extra = nals <= SIZE_MAX / 2u ? nals * 2u : SIZE_MAX;
    } else if (lengthBytes != 4u) {
        extra = sampleBytes;
    }
    size_t total = (extra > SIZE_MAX - sampleBytes) ? SIZE_MAX : (sampleBytes + extra);
    if (alignment > 1u) {
        const size_t a = alignment > SIZE_MAX ? SIZE_MAX : (size_t)alignment;
        if (total <= SIZE_MAX - (a - 1u)) total = ((total + a - 1u) / a) * a;
        else total = SIZE_MAX;
    }
    return total;
}

static bool nal_header_mutates_dpb(bool hevc, const uint8_t *header, size_t headerLen, bool *malformedOut) {
    if (headerLen < (hevc ? 2u : 1u) || (header[0] & 0x80u)) {
        *malformedOut = true;
        return true;
    }
    if (hevc) {
        if (!(header[1] & 7u)) {
            *malformedOut = true;
            return true;
        }
        if ((header[0] & 1u) || (header[1] >> 3)) return false;
        const uint8_t type = header[0] >> 1;
        if (type >= 22u) return false;
        /* IRAP (BLA/IDR/CRA: 16..21) and regular reference slices (TRAIL_R=1, TSA_R=3, STSA_R=5)
         * mutate DPB state. Even SLNR (0, 2, 4) and RADL/RASL (6..9) do not invalidate trailing refs. */
        if (type >= 16u && type <= 21u) return true;
        if (type < 6u) return (type & 1u) != 0u;
        return false;
    }
    const uint8_t type = header[0] & 31u;
    const uint8_t nri = (header[0] >> 5) & 3u;
    if (type == 5u) return true;
    if (type >= 1u && type <= 4u) return nri != 0u;
    return false;
}

bool garnet_vt_nal_sample_mutates_dpb(uint32_t codec, uint32_t lengthBytes, garnet_vt_sample_reader readSample,
                                      const void *sample, size_t sampleBytes) {
    if ((codec != 'avc1' && codec != 'hvc1') || !readSample || !sample || !sampleBytes ||
        (lengthBytes != 1u && lengthBytes != 2u && lengthBytes != 4u))
        return true;
    const bool hevc = (codec == 'hvc1');
    const size_t headerLen = hevc ? 2u : 1u;
    for (size_t offset = 0; offset < sampleBytes;) {
        uint8_t prefix[4];
        if (sampleBytes - offset < lengthBytes || !readSample(sample, offset, prefix, lengthBytes))
            return true;
        uint32_t length = 0;
        for (uint32_t i = 0; i < lengthBytes; ++i) length = (length << 8) | prefix[i];
        offset += lengthBytes;
        uint8_t header[2];
        if (length < headerLen || length > sampleBytes - offset ||
            !readSample(sample, offset, header, headerLen))
            return true;
        bool malformed = false;
        if (nal_header_mutates_dpb(hevc, header, headerLen, &malformed) || malformed)
            return true;
        offset += length;
    }
    return false;
}

bool garnet_vt_nal_sample_is_rasl(uint32_t lengthBytes, garnet_vt_sample_reader readSample,
                                  const void *sample, size_t sampleBytes) {
    if (!readSample || !sample || (lengthBytes != 1u && lengthBytes != 2u && lengthBytes != 4u)) return false;
    bool found = false;
    for (size_t offset = 0; offset < sampleBytes;) {
        uint8_t prefix[4], header[2];
        if (sampleBytes - offset < lengthBytes || !readSample(sample, offset, prefix, lengthBytes)) return false;
        uint32_t length = 0;
        for (uint32_t i = 0; i < lengthBytes; ++i) length = (length << 8) | prefix[i];
        offset += lengthBytes;
        if (length < 2u || length > sampleBytes - offset || !readSample(sample, offset, header, 2u)) return false;
        const uint8_t type = (header[0] >> 1) & 63u;
        const bool baseLayer = !(header[0] & 1u) && !(header[1] >> 3);
        if (baseLayer && type < 32u) {
            if (type != 8u && type != 9u) return false;
            found = true;
        }
        offset += length;
    }
    return found;
}

struct nal_mem_slice {
    const uint8_t *data;
    size_t bytes;
};

static bool read_mem_slice(const void *ctx, size_t offset, void *output, size_t length) {
    const struct nal_mem_slice *slice = ctx;
    if (offset > slice->bytes || length > slice->bytes - offset) return false;
    memcpy(output, slice->data + offset, length);
    return true;
}

bool garnet_vt_annexb_mutates_dpb(uint32_t codec, const uint8_t *data, size_t bytes, uint32_t nalLengthSize) {
    if ((codec != 'avc1' && codec != 'hvc1') || !data || !bytes) return true;
    if (nalLengthSize) {
        const struct nal_mem_slice slice = { .data = data, .bytes = bytes };
        return garnet_vt_nal_sample_mutates_dpb(codec, nalLengthSize, read_mem_slice, &slice, bytes);
    }
    const bool hevc = (codec == 'hvc1');
    const size_t headerLen = hevc ? 2u : 1u;
    size_t pos = 0;
    bool sawAny = false;
    while (pos < bytes) {
        size_t zeros = 0;
        while (pos < bytes) {
            if (data[pos] == 0u) {
                ++zeros;
                ++pos;
            } else if (data[pos] == 1u && zeros >= 2u) {
                ++pos;
                break;
            } else {
                zeros = 0;
                ++pos;
            }
        }
        if (pos >= bytes) break;
        const size_t nalStart = pos;
        zeros = 0;
        while (pos < bytes) {
            if (data[pos] == 0u) {
                ++zeros;
                ++pos;
            } else if (data[pos] == 1u && zeros >= 2u) {
                pos -= zeros;
                break;
            } else {
                zeros = 0;
                ++pos;
            }
        }
        const size_t nalLen = pos - nalStart;
        if (nalLen < headerLen) return true;
        sawAny = true;
        bool malformed = false;
        if (nal_header_mutates_dpb(hevc, data + nalStart, headerLen, &malformed) || malformed)
            return true;
    }
    return !sawAny;
}

VkResult garnet_vt_pack_nal_sample(uint32_t codec, uint32_t lengthBytes, garnet_vt_sample_reader readSample, const void *sample,
                                   size_t sampleBytes, uint8_t *bitstream, size_t capacity,
                                   uint32_t *sliceOffsets, uint32_t maxSlices, size_t *bytesWritten,
                                   uint32_t *sliceCount) {
    *bytesWritten = 0;
    *sliceCount = 0;
    if (codec != 'avc1' && codec != 'hvc1') return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    if (lengthBytes != 1 && lengthBytes != 2 && lengthBytes != 4)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const bool hevc = codec == 'hvc1';
    static const uint8_t startCode[] = {0, 0, 0, 1};
    if (capacity > UINT32_MAX) capacity = UINT32_MAX;
    uint32_t slices = 0;
    size_t output = 0;
    for (size_t offset = 0; offset < sampleBytes;) {
        uint8_t prefix[4];
        if (sampleBytes - offset < lengthBytes || !readSample(sample, offset, prefix, lengthBytes))
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        uint32_t length = 0;
        for (uint32_t index = 0; index < lengthBytes; ++index)
            length = (length << 8) | prefix[index];
        offset += lengthBytes;
        uint8_t header[2];
        const size_t headerLength = hevc ? 2 : 1;
        if (length < headerLength || length > sampleBytes - offset ||
            !readSample(sample, offset, header, headerLength))
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        const size_t nalOffset = offset;
        offset += length;
        if (header[0] & 0x80u) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        if (hevc) {
            if (!(header[1] & 7u)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            /* H.265 7.4.2.2: decoders ignore enhancement layers and reserved or unspecified NAL types. */
            if ((header[0] & 1u) || (header[1] >> 3)) continue;
            const uint8_t type = header[0] >> 1;
            if (type > 9 && (type < 16 || type > 21)) continue;
        } else {
            const uint8_t type = header[0] & 31u;
            /* H.264 7.4.1: parameter sets, SEI, extensions (14, 15, 20) and reserved or unspecified types carry no
             * primary slice. Data partitions (2..4) stay rejected. */
            if (type == 0 || type >= 6) continue;
            if (type != 1 && type != 5) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        }
        if (length == headerLength) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        if (slices == maxSlices || capacity - output < sizeof(startCode) ||
            capacity - output - sizeof(startCode) < length) return VK_INCOMPLETE;
        sliceOffsets[slices++] = (uint32_t)output;
        memcpy(bitstream + output, startCode, sizeof(startCode));
        output += sizeof(startCode);
        if (!readSample(sample, nalOffset, bitstream + output, length))
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        output += length;
    }
    if (!slices) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    *bytesWritten = output;
    *sliceCount = slices;
    return VK_SUCCESS;
}

VkResult garnet_vt_pack_encoded_nals(uint32_t codec, const uint8_t *annex, size_t annexBytes,
                                     uint8_t *sample, size_t capacity, size_t *bytesWritten) {
    *bytesWritten = 0;
    if (codec != 'avc1' && codec != 'hvc1') return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    if (!annex || annexBytes > UINT32_MAX) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const bool hevc = codec == 'hvc1';
    size_t delimiter = 0;
    while (delimiter < annexBytes && !annex[delimiter]) ++delimiter;
    if (delimiter < 2 || delimiter == annexBytes || annex[delimiter] != 1) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;

    size_t output = 0;
    bool hasPicture = false;
    for (;;) {
        const size_t start = delimiter + 1;
        size_t zeros = 0;
        for (delimiter = start; delimiter < annexBytes; ++delimiter) {
            const uint8_t byte = annex[delimiter];
            if (!byte) ++zeros;
            else if (byte == 1 && zeros >= 2) break;
            else zeros = 0;
        }
        const size_t length = delimiter - zeros - start;
        if (length < (hevc ? 2u : 1u) || (annex[start] & 0x80u)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        if (hevc) {
            if ((annex[start] & 1u) || (annex[start + 1] >> 3) || !(annex[start + 1] & 7u))
                return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            hasPicture |= (annex[start] >> 1) < 32;
        } else {
            const uint8_t type = annex[start] & 31u;
            if (!type || type >= 24) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            hasPicture |= type == 1 || type == 5;
        }
        if (UINT32_MAX - output < 4 || UINT32_MAX - output - 4 < length) return VK_ERROR_OUT_OF_HOST_MEMORY;
        if (sample) {
            if (capacity - output < 4 || capacity - output - 4 < length) return VK_INCOMPLETE;
            sample[output] = (uint8_t)(length >> 24);
            sample[output + 1] = (uint8_t)(length >> 16);
            sample[output + 2] = (uint8_t)(length >> 8);
            sample[output + 3] = (uint8_t)length;
            memcpy(sample + output + 4, annex + start, length);
        }
        output += 4 + length;
        if (delimiter == annexBytes) break;
    }
    if (!hasPicture) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    *bytesWritten = output;
    return VK_SUCCESS;
}
