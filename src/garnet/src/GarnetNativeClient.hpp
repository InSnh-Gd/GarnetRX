// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetNativeClient.hpp: Wire-shape dispatch contract (selectors 0..45) and
// IOAccelGarnetNativeClient ('GRNT' native GPU user client).
// Class name MUST begin with "IOAccel" so macOS WindowServer and sandboxed
// applications pass iokit-open profiles.

#ifndef GarnetNativeClient_hpp
#define GarnetNativeClient_hpp

#include <stdint.h>

#include "GarnetNativeABI.h"

namespace garnet {
namespace native_abi {

// Declarative wire-contract entry for one 'GRNT' externalMethod selector.
// Shared directly between IOAccelGarnetNativeClient::externalMethod() and host
// ABI-contract tests so the kernel dispatch table and tests cannot drift.
struct SelectorWireSpec {
    uint32_t selector;
    uint32_t canonical;
    bool     defined;          // false for unassigned gaps (33..38) and >= 46
    bool     active;           // true for live handlers; false for retired/reserved
    uint32_t scalarIn;
    uint32_t scalarOut;
    uint32_t scalarOutAlt;     // optional second valid scalarOut (e.g. QUERYINFO=8)
    uint32_t structInMin;
    uint32_t structInMax;
    uint32_t structOutMin;
    uint32_t structOutMax;
    bool     structOutSi1x4;   // READREGS: structOutSize == si[1] * 4 with 1 <= si[1] <= 16
};

constexpr SelectorWireSpec make_fixed(uint32_t sel, uint32_t canon, bool active,
                                      uint32_t sic, uint32_t soc,
                                      uint32_t sis, uint32_t sos) {
    return SelectorWireSpec{ sel, canon, true, active, sic, soc, soc, sis, sis, sos, sos, false };
}

constexpr SelectorWireSpec make_opt_sout(uint32_t sel, uint32_t canon, bool active,
                                         uint32_t sic, uint32_t soc, uint32_t socAlt,
                                         uint32_t sis, uint32_t sos) {
    return SelectorWireSpec{ sel, canon, true, active, sic, soc, socAlt, sis, sis, sos, sos, false };
}

constexpr SelectorWireSpec make_var_stin(uint32_t sel, uint32_t canon, bool active,
                                         uint32_t sic, uint32_t soc,
                                         uint32_t sisMin, uint32_t sisMax, uint32_t sos) {
    return SelectorWireSpec{ sel, canon, true, active, sic, soc, soc, sisMin, sisMax, sos, sos, false };
}

constexpr SelectorWireSpec make_opt_stout(uint32_t sel, uint32_t canon, bool active,
                                          uint32_t sic, uint32_t soc,
                                          uint32_t sis, uint32_t sosMin, uint32_t sosMax) {
    return SelectorWireSpec{ sel, canon, true, active, sic, soc, soc, sis, sis, sosMin, sosMax, false };
}

constexpr uint32_t kShadowBindOutV1Bytes = 32u;

constexpr SelectorWireSpec make_readregs(uint32_t sel) {
    return SelectorWireSpec{ sel, sel, true, true, 3u, 0u, 0u, 0u, 0u, 4u, 64u, true };
}

constexpr SelectorWireSpec make_unassigned(uint32_t sel) {
    return SelectorWireSpec{ sel, sel, false, false, 0u, 0u, 0u, 0u, 0u, 0u, 0u, false };
}

constexpr uint32_t kSubmitStructInMin =
    static_cast<uint32_t>(sizeof(rdna4n_cs_in) + sizeof(rdna4n_cs_ib));
constexpr uint32_t kSubmitStructInMax =
    static_cast<uint32_t>(sizeof(rdna4n_cs_in) + RDNA4N_MAX_IBS * sizeof(rdna4n_cs_ib));
constexpr uint32_t kSdmaSubmitStructInMin =
    static_cast<uint32_t>(sizeof(rdna4n_sdma_submit_in) + sizeof(rdna4n_cs_ib));
constexpr uint32_t kSdmaSubmitStructInMax =
    static_cast<uint32_t>(sizeof(rdna4n_sdma_submit_in) + RDNA4N_MAX_IBS * sizeof(rdna4n_cs_ib));
constexpr uint32_t kTimelineSubmitStructInMin =
    static_cast<uint32_t>(sizeof(rdna4n_cs_timeline_in) + sizeof(rdna4n_cs_ib));
constexpr uint32_t kTimelineSubmitStructInMax =
    static_cast<uint32_t>(sizeof(rdna4n_cs_timeline_in) +
                          2u * RDNA4N_TIMELINE_MAX_DEPS * sizeof(rdna4n_timeline_dep) +
                          RDNA4N_MAX_IBS * sizeof(rdna4n_cs_ib));

// Complete table for selectors 0..62 (RDNA4N_SEL_COUNT_MAX == 63; slot 61 reserved for GEMVA_BATCH).
constexpr SelectorWireSpec kSelectorWireTable[RDNA4N_SEL_COUNT_MAX] = {
    /*  0 */ make_fixed(RDNA4N_SEL_HELLO, RDNA4N_SEL_HELLO, true, 2u, 4u, 0u, 0u),
    /*  1 */ make_opt_sout(RDNA4N_SEL_QUERYINFO, RDNA4N_SEL_QUERYINFO, true, 0u, 0u, RDNA4N_CHIP_INFO_WORDS, 0u, sizeof(rdna4n_info)),
    /*  2 */ make_readregs(RDNA4N_SEL_READREGS),
    /*  3 */ make_fixed(RDNA4N_SEL_BOCREATE, RDNA4N_SEL_BOCREATE, true, 0u, 4u, sizeof(rdna4n_gem_create_in), 0u),
    /*  4 */ make_fixed(RDNA4N_SEL_BOFREE, RDNA4N_SEL_BOFREE, true, 1u, 0u, 0u, 0u),
    /*  5 */ make_fixed(RDNA4N_SEL_GEMVA, RDNA4N_SEL_GEMVA, true, 0u, 0u, sizeof(rdna4n_gem_va), 0u),
    /*  6 */ make_fixed(RDNA4N_SEL_CTX, RDNA4N_SEL_CTX, true, 0u, 0u, sizeof(rdna4n_ctx), sizeof(rdna4n_ctx)),
    /*  7 */ make_var_stin(RDNA4N_SEL_SUBMIT, RDNA4N_SEL_SUBMIT, true, 0u, 1u, kSubmitStructInMin, kSubmitStructInMax, 0u),
    /*  8 */ make_fixed(RDNA4N_SEL_WAITSEQ, RDNA4N_SEL_WAITSEQ, true, 3u, 3u, 0u, 0u),
    /*  9 */ make_unassigned(9u),
    /* 10 */ make_unassigned(10u),
    /* 11 */ make_unassigned(11u),
    /* 12 */ make_unassigned(12u),
    /* 13 */ make_unassigned(13u),
    /* 14 */ make_unassigned(14u),
    /* 15 */ make_fixed(RDNA4N_SEL_DAL_STEP, RDNA4N_SEL_DAL_STEP, false, 2u, 0u, 0u, sizeof(rdna4n_dal_result)),
    /* 16 */ make_fixed(RDNA4N_SEL_MODE_TRIAL, RDNA4N_SEL_MODE_TRIAL, false, 3u, 0u, 0u, sizeof(rdna4n_mode_result)),
    /* 17 */ make_fixed(RDNA4N_SEL_MODE_HOLD, RDNA4N_SEL_MODE_HOLD, false, 2u, 0u, 0u, sizeof(rdna4n_mode_result)),
    /* 18 */ make_fixed(RDNA4N_SEL_MODE_RELEASE, RDNA4N_SEL_MODE_RELEASE, false, 1u, 0u, 0u, sizeof(rdna4n_mode_result)),
    /* 19 */ make_fixed(RDNA4N_SEL_METAL_NUB_PUBLISH, RDNA4N_SEL_METAL_NUB_PUBLISH, false, 0u, 0u, 0u, 0u),
    /* 20 */ make_fixed(RDNA4N_SEL_METAL_NUB_WITHDRAW, RDNA4N_SEL_METAL_NUB_WITHDRAW, false, 0u, 0u, 0u, 0u),
    /* 21 */ make_fixed(RDNA4N_SEL_BO_IMPORT_HOST, RDNA4N_SEL_BO_IMPORT_HOST, true, 4u, 4u, 0u, 0u),
    /* 22 */ make_unassigned(22u),
    /* 23 */ make_unassigned(23u),
    /* 24 */ make_unassigned(24u),
    /* 25 */ make_unassigned(25u),
    /* 26 */ make_unassigned(26u),
    /* 27 */ make_fixed(RDNA4N_SEL_BUFFER_COPY, RDNA4N_SEL_BUFFER_COPY, true, 0u, 1u, sizeof(rdna4n_buffer_op), 0u),
    /* 28 */ make_fixed(RDNA4N_SEL_BUFFER_FILL, RDNA4N_SEL_BUFFER_FILL, true, 0u, 1u, sizeof(rdna4n_buffer_op), 0u),
    /* 29 */ make_fixed(RDNA4N_SEL_QUERY_VIDEO, RDNA4N_SEL_QUERY_VIDEO, true, 0u, 0u, 0u, sizeof(rdna4n_video_info)),
    /* 30 */ make_fixed(RDNA4N_SEL_BOCREATE_APP, RDNA4N_SEL_BOCREATE, true, 0u, 4u, sizeof(rdna4n_gem_create_in), 0u),
    /* 31 */ make_fixed(RDNA4N_SEL_BO_IMPORT_HOST_APP, RDNA4N_SEL_BO_IMPORT_HOST, true, 4u, 4u, 0u, 0u),
    /* 32 */ make_fixed(RDNA4N_SEL_QUERY_TIMESTAMP, RDNA4N_SEL_QUERY_TIMESTAMP, true, 0u, 1u, 0u, 0u),
    /* 33 */ make_unassigned(33u),
    /* 34 */ make_unassigned(34u),
    /* 35 */ make_unassigned(35u),
    /* 36 */ make_unassigned(36u),
    /* 37 */ make_unassigned(37u),
    /* 38 */ make_unassigned(38u),
    /* 39 */ make_fixed(RDNA4N_SEL_BUFFER_COPY_APP, RDNA4N_SEL_BUFFER_COPY, true, 0u, 1u, sizeof(rdna4n_buffer_op), 0u),
    /* 40 */ make_fixed(RDNA4N_SEL_SDMA_RING_ALLOC, RDNA4N_SEL_SDMA_RING_ALLOC, true, 0u, 0u, sizeof(rdna4n_sdma_ring_alloc_in), sizeof(rdna4n_sdma_ring_alloc_out)),
    /* 41 */ make_fixed(RDNA4N_SEL_SDMA_RING_FREE, RDNA4N_SEL_SDMA_RING_FREE, true, 1u, 0u, 0u, 0u),
    /* 42 */ make_var_stin(RDNA4N_SEL_SDMA_SUBMIT, RDNA4N_SEL_SDMA_SUBMIT, true, 0u, 0u, kSdmaSubmitStructInMin, kSdmaSubmitStructInMax, sizeof(rdna4n_sdma_submit_out)),
    /* 43 */ make_fixed(RDNA4N_SEL_SDMA_QUERY, RDNA4N_SEL_SDMA_QUERY, true, 0u, 0u, 0u, sizeof(rdna4n_sdma_query_out)),
    /* 44 */ make_opt_stout(RDNA4N_SEL_IOSURF_SHADOW_BIND, RDNA4N_SEL_IOSURF_SHADOW_BIND, false, 0u, 0u, sizeof(rdna4n_iosurf_shadow_bind_in), kShadowBindOutV1Bytes, sizeof(rdna4n_iosurf_shadow_bind_out)),
    /* 45 */ make_fixed(RDNA4N_SEL_IOSURF_SHADOW_SEED, RDNA4N_SEL_IOSURF_SHADOW_SEED, false, 0u, 0u, sizeof(rdna4n_iosurf_shadow_seed_in), sizeof(rdna4n_iosurf_shadow_seed_out)),
    /* 46 */ make_fixed(RDNA4N_SEL_TIMELINE_CREATE, RDNA4N_SEL_TIMELINE_CREATE, true, 0u, 0u, sizeof(rdna4n_timeline_create_in), sizeof(rdna4n_timeline_create_out)),
    /* 47 */ make_fixed(RDNA4N_SEL_TIMELINE_DESTROY, RDNA4N_SEL_TIMELINE_DESTROY, true, 1u, 0u, 0u, 0u),
    /* 48 */ make_fixed(RDNA4N_SEL_TIMELINE_QUERY, RDNA4N_SEL_TIMELINE_QUERY, true, 1u, 2u, 0u, 0u),
    /* 49 */ make_fixed(RDNA4N_SEL_TIMELINE_SIGNAL, RDNA4N_SEL_TIMELINE_SIGNAL, true, 2u, 1u, 0u, 0u),
    /* 50 */ make_fixed(RDNA4N_SEL_TIMELINE_WAIT, RDNA4N_SEL_TIMELINE_WAIT, true, 0u, 0u, sizeof(rdna4n_timeline_wait_in), sizeof(rdna4n_timeline_wait_out)),
    /* 51 */ make_fixed(RDNA4N_SEL_TIMELINE_WAIT_ASYNC, RDNA4N_SEL_TIMELINE_WAIT_ASYNC, true, 3u, 1u, 0u, 0u),
    /* 52 */ make_fixed(RDNA4N_SEL_TIMELINE_EXPORT, RDNA4N_SEL_TIMELINE_EXPORT, true, 1u, 1u, 0u, 0u),
    /* 53 */ make_fixed(RDNA4N_SEL_TIMELINE_IMPORT, RDNA4N_SEL_TIMELINE_IMPORT, true, 1u, 2u, 0u, 0u),
    /* 54 */ make_var_stin(RDNA4N_SEL_SUBMIT_TIMELINE, RDNA4N_SEL_SUBMIT_TIMELINE, true, 0u, 0u, kTimelineSubmitStructInMin, kTimelineSubmitStructInMax, sizeof(rdna4n_cs_timeline_out)),
    /* 55 */ make_fixed(RDNA4N_SEL_UMQ_CREATE, RDNA4N_SEL_UMQ_CREATE, true, 0u, 0u, sizeof(rdna4n_umq_create_in), sizeof(rdna4n_umq_create_out)),
    /* 56 */ make_fixed(RDNA4N_SEL_UMQ_DESTROY, RDNA4N_SEL_UMQ_DESTROY, true, 1u, 0u, 0u, 0u),
    /* 57 */ make_fixed(RDNA4N_SEL_TRACE_CTRL, RDNA4N_SEL_TRACE_CTRL, true, 0u, 0u, sizeof(rdna4n_trace_ctrl_in), sizeof(rdna4n_trace_ctrl_out)),
    /* 58 */ make_fixed(RDNA4N_SEL_TRACE_READ, RDNA4N_SEL_TRACE_READ, true, 0u, 0u, 0u, sizeof(rdna4n_trace_read_out)),
    /* 59 */ make_fixed(RDNA4N_SEL_IOACCEL_RES_IMPORT, RDNA4N_SEL_IOACCEL_RES_IMPORT, true, 0u, 0u, sizeof(rdna4n_ioaccel_res_import_in), sizeof(rdna4n_ioaccel_res_import_out)),
    /* 60 */ make_fixed(RDNA4N_SEL_IOACCEL_RES_SYNC_STATE, RDNA4N_SEL_IOACCEL_RES_SYNC_STATE, true, 0u, 0u, sizeof(rdna4n_ioaccel_res_sync_in), sizeof(rdna4n_ioaccel_res_sync_out)),
    /* 61 */ make_unassigned(61u),
    /* 62 */ make_fixed(RDNA4N_SEL_PROTECTED_IOSURF_IMPORT, RDNA4N_SEL_PROTECTED_IOSURF_IMPORT, true, 0u, 0u, sizeof(rdna4n_protected_iosurf_import_in), sizeof(rdna4n_protected_iosurf_import_out)),
};

constexpr bool selector_wire_args_ok(uint32_t rawSel,
                                     uint32_t sic, uint32_t soc,
                                     uint32_t sis, uint32_t sos,
                                     bool hasStIn, bool hasStOut,
                                     bool hasScalarOut = true,
                                     uint64_t si1 = 0ull) {
    if (rawSel >= RDNA4N_SEL_COUNT_MAX) return false;
    const SelectorWireSpec &sp = kSelectorWireTable[rawSel];
    if (!sp.defined) return false;
    if (sic != sp.scalarIn) return false;
    if (soc != sp.scalarOut && soc != sp.scalarOutAlt) return false;
    if (soc > 0u && !hasScalarOut) return false;
    if (sis < sp.structInMin || sis > sp.structInMax) return false;
    if (sis > 0u && !hasStIn) return false;
    if (sp.structOutSi1x4) {
        if (si1 < 1ull || si1 > 16ull) return false;
        if (sos != static_cast<uint32_t>(si1) * 4u) return false;
    } else {
        if (sos != sp.structOutMin && sos != sp.structOutMax) return false;
    }
    if (sos > 0u && !hasStOut) return false;
    return true;
}

constexpr bool selector_is_retired_unsupported(uint32_t rawSel) {
    if (rawSel >= RDNA4N_SEL_COUNT_MAX) return true;
    const SelectorWireSpec &sp = kSelectorWireTable[rawSel];
    return !sp.defined ||
           rawSel == RDNA4N_SEL_METAL_NUB_PUBLISH ||
           rawSel == RDNA4N_SEL_METAL_NUB_WITHDRAW ||
           rawSel == RDNA4N_SEL_IOSURF_SHADOW_BIND ||
           rawSel == RDNA4N_SEL_IOSURF_SHADOW_SEED;
}

} // namespace native_abi
} // namespace garnet

#ifndef GARNET_NATIVE_WIRE_SPEC_ONLY

#include <IOKit/IOUserClient.h>
#include "amd/native_s1c.h"

class GarnetDriver;

class IOAccelGarnetNativeClient : public IOUserClient {
    OSDeclareDefaultStructors(IOAccelGarnetNativeClient)

public:
    static IOAccelGarnetNativeClient *create(IOService *provider, task_t task,
                                             void *securityID, UInt32 type,
                                             uint32_t route);
    static IOAccelGarnetNativeClient *createDelegated(IOService *provider, task_t task,
                                                      void *securityID, UInt32 type,
                                                      IOUserClient *delegateClient);
    static void latchBootArgs();
    static IOReturn dispatchAsyncResult64(OSAsyncReference64 reference,
                                          IOReturn result,
                                          io_user_reference_t args[],
                                          UInt32 numArgs);

    bool     start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void     stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    void     free(void) APPLE_KEXT_OVERRIDE;
    IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
    IOReturn clientDied(void) APPLE_KEXT_OVERRIDE;

    void     closeDelegated(bool releaseSelf);
    bool     readGpuTime(uint64_t *lastSubmittedAbsTime, uint64_t *accumulatedGpuTimeNs) const;

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch, OSObject *target,
                            void *reference) APPLE_KEXT_OVERRIDE;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
                                 IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;

private:
    bool openSession(IOService *provider, task_t task, void *securityID, uint32_t route);
    void closeSession(const char *how);
    bool enterClientOp(amdgpu::N1cRef *outRef) const;
    void leaveClientOp() const;

    task_t            fTask           { nullptr };
    GarnetDriver     *fDriver         { nullptr };
    IOUserClient     *fDelegateClient { nullptr };
    uint32_t          fDeviceIndex    { 0u };
    uint32_t          fRoute          { 0u };
    uint32_t          fRole           { 0u };
    uint32_t          fUid            { 0u };
    volatile uint32_t fOpen           { 0u };
    mutable volatile uint32_t fInFlight { 0u };
    bool              fDelegated      { false };
    volatile uint32_t fHelloDone      { 0u };
    amdgpu::N1cRef    fRef            {};
};

#endif /* GARNET_NATIVE_WIRE_SPEC_ONLY */

#endif /* GarnetNativeClient_hpp */
