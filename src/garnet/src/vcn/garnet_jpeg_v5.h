#pragma once

#include <stddef.h>
#include <stdint.h>

#include "garnet_vcn_ring.h"
#include "garnet_jpeg_v5_pure.h"

namespace amdgpu::jpeg5 {

struct JpegIbSummary {
    uint64_t bitstreamVa;
    uint32_t bitstreamBytes;
    uint64_t outputVa;
    uint32_t lumaOffset;
    uint32_t chromaOffset;
    uint32_t chromaVOffset;
    uint32_t pitchBytes;
    uint32_t uvPitchBytes;
    bool fcEnabled;
    bool cropEnabled;
};

class JpegRingPackets {
public:
    JpegRingPackets(uint32_t *buffer, size_t capacity) : buffer_(buffer), capacity_(capacity) {}

    size_t size() const { return used_; }
    bool regWrite(uint32_t reg, uint32_t value);
    bool regWait(uint32_t reg, uint32_t mask);
    bool nop();
    bool mmhubAwake(bool on);
    bool indirectBuffer(uint32_t dataVmid, uint64_t ibMc, uint32_t ibDwords, uint64_t ringMc);
    bool fence(uint64_t fenceMc, uint32_t seq);
    bool padTo(size_t targetDwords);

private:
    bool append2(uint32_t w0, uint32_t w1);
    bool packet(uint32_t reg, uint32_t cond, uint32_t type, uint32_t value);

    uint32_t *buffer_;
    size_t capacity_;
    size_t used_ = 0;
};

/*
 * Validate a VCN 5.0 (RDECODE_JPEG_VER_3) JRBC decode IB fail-closed.
 * Enforces strict register allowlist, soft-reset bracketing, bitstream/output
 * DMA mapping bounds, valid tiling/ROI parameters, completion polls, and stop.
 */
bool validate_jpeg5_ib(const uint32_t *words, size_t count,
                       const amdgpu::vcn5::IbMappings &mappings,
                       JpegIbSummary *summaryOut = nullptr);

/*
 * Copy a user JPEG 5.0 IB into a kernel-private buffer and validate it before
 * hardware dispatch. Returns staged dword count, or 0 on rejection.
 */
size_t stage_jpeg5_ib(const amdgpu::vcn5::IbRange &range,
                      uint32_t *dstWords, size_t capacity,
                      const amdgpu::vcn5::IbMappings &mappings,
                      JpegIbSummary *summaryOut = nullptr);

/*
 * Pad a validated IB with NOPs to the fetch alignment. Returns the new size, 0 on failure.
 */
size_t pad_jpeg5_ib(uint32_t *words, size_t dwords, size_t capacity);

/*
 * Pack one JRBC ring block: MMHUB wake, IB (kernel copy, VMID 0) with the client's
 * VMID for its data, fence write, IH trap, and NOP padding. All addresses but the
 * data behind `dataVmid` are MC addresses.
 */
bool build_jpeg5_ring_submission(uint32_t dataVmid, uint64_t ibMc, uint32_t ibDwords, uint64_t ringMc,
                                 uint64_t fenceMc, uint32_t seq,
                                 uint32_t (&outBlock)[GARNET_JPEG5_SUBMIT_BLOCK_DWORDS]);

/*
 * Pack a JRBC fence-only probe block for boot/bringup health checks.
 */
bool build_jpeg5_fence_probe(uint64_t fenceMc, uint32_t seq,
                             uint32_t (&outBlock)[GARNET_JPEG5_SUBMIT_BLOCK_DWORDS]);

} // namespace amdgpu::jpeg5
