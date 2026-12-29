/* Fuzzes the H.264, H.265 and AV1 frame planners with one stream per input. Reference state carries
 * over from frame to frame, because reference marking is where the bounds matter.
 * Run it with: make fuzz FUZZ_SECONDS=60
 *
 * An input is a list of records: kind (1 byte), length (2 bytes, little endian), payload. */
#include "garnet_vt_av1.h"
#include "garnet_vt_av1_decode.h"
#include "garnet_vt_h264.h"
#include "garnet_vt_h265.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum { FUZZ_SPS264, FUZZ_PPS264, FUZZ_FRAME264, FUZZ_VPS265, FUZZ_SPS265, FUZZ_PPS265, FUZZ_FRAME265,
       FUZZ_SEQ_AV1, FUZZ_TU_AV1, FUZZ_KINDS };
enum { FUZZ_MAX_PLANS = 8 };

struct fuzz_nal { const uint8_t *data; size_t bytes; };

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static struct garnet_vt_h264_parameters h264;
    static struct garnet_vt_h264_dpb h264Dpb;
    static struct garnet_vt_h264_native_plan h264Plan;
    static struct garnet_vt_h265_parameters h265;
    static struct garnet_vt_h265_dpb h265Dpb;
    static struct garnet_vt_h265_native_plan h265Plan;
    static struct garnet_vt_av1_parameters av1, av1Next;
    static struct garnet_vt_av1_dpb av1Dpb;
    static struct garnet_vt_av1_native_plan av1Plans[FUZZ_MAX_PLANS];
    struct fuzz_nal sps264 = {0}, pps264 = {0}, nals265[3] = {{0}};
    bool h264Ok = false, h265Ok = false, av1Ok = false;
    memset(&h264Dpb, 0, sizeof(h264Dpb));
    memset(&h265Dpb, 0, sizeof(h265Dpb));
    memset(&av1Dpb, 0, sizeof(av1Dpb));
    garnet_vt_av1_dpb_reset(&av1Dpb);

    while (size >= 3u) {
        const unsigned kind = data[0] % FUZZ_KINDS;
        const bool flag = (data[0] & 0x80u) != 0u;
        size_t bytes = data[1] | (size_t)data[2] << 8;
        data += 3;
        size -= 3;
        if (bytes > size) bytes = size;
        /* A private copy, so that ASan sees a read past the payload. */
        uint8_t *copy = malloc(bytes + 4u);
        if (!copy) return 0;
        memcpy(copy, "\0\0\0\1", 4u);
        memcpy(copy + 4, data, bytes);
        const uint32_t offset = 0u;
        switch (kind) {
        case FUZZ_SPS264: sps264 = (struct fuzz_nal){ data, bytes }; break;
        case FUZZ_PPS264:
            pps264 = (struct fuzz_nal){ data, bytes };
            h264Ok = sps264.data && garnet_vt_h264_parameters_init(&h264, sps264.data, sps264.bytes,
                                                                   pps264.data, pps264.bytes) == VK_SUCCESS;
            break;
        case FUZZ_FRAME264:
            if (!h264Ok) break;
            if (flag) h264.spsList[0].flags.gaps_in_frame_num_value_allowed_flag = 1u;
            if (garnet_vt_h264_plan_frame(&h264, copy, bytes + 4u, &offset, 1u, &h264Dpb, &h264Plan) == VK_SUCCESS) {
                if (h264Plan.refCount > 16u || h264Plan.setupSlot > 16u) abort();
                h264Dpb = h264Plan.nextDpb;
            }
            break;
        case FUZZ_VPS265: nals265[0] = (struct fuzz_nal){ data, bytes }; break;
        case FUZZ_SPS265: nals265[1] = (struct fuzz_nal){ data, bytes }; break;
        case FUZZ_PPS265: {
            nals265[2] = (struct fuzz_nal){ data, bytes };
            const uint8_t *const nals[3] = { nals265[0].data, nals265[1].data, nals265[2].data };
            const size_t sizes[3] = { nals265[0].bytes, nals265[1].bytes, nals265[2].bytes };
            h265Ok = nals[0] && nals[1] && garnet_vt_h265_parameters_init(&h265, nals, sizes) == VK_SUCCESS;
            break;
        }
        case FUZZ_FRAME265:
            if (h265Ok && garnet_vt_h265_plan_frame(&h265, copy, bytes + 4u, &offset, 1u, &h265Dpb,
                                                    &h265Plan) == VK_SUCCESS) {
                h265Dpb = h265Plan.nextDpb;
            }
            break;
        case FUZZ_SEQ_AV1: av1Ok = garnet_vt_av1_parse_sequence(&av1, copy + 4, bytes) == VK_SUCCESS; break;
        case FUZZ_TU_AV1: {
            uint32_t count = 0u;
            if (!av1Ok) break;
            const VkExtent2D extent = { av1.sequence.max_frame_width_minus_1 + 1u,
                                        av1.sequence.max_frame_height_minus_1 + 1u };
            if (garnet_vt_av1_plan_tu(&av1, copy + 4, bytes, extent, &av1Dpb, av1Plans, FUZZ_MAX_PLANS, &count,
                                      &av1Next) == VK_SUCCESS) {
                if (count > FUZZ_MAX_PLANS) abort();
                if (count) av1Dpb = av1Plans[count - 1u].nextDpb;
            }
            break;
        }
        }
        free(copy);
        data += bytes;
        size -= bytes;
    }
    return 0;
}
