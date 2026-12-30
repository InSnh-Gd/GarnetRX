// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetUserClient.hpp: Root-only diagnostic IOUserClient (type 0, ABI 6).

#ifndef GarnetUserClient_hpp
#define GarnetUserClient_hpp

#include <stdint.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOUserClient.h>

#include "GarnetUserClientABI.h"
#include "amd/amdgpu_vram.h"

class GarnetDriver;

class GarnetUserClient : public IOUserClient {
    OSDeclareDefaultStructors(GarnetUserClient)

public:
    static constexpr uint32_t kMaxAllocs = 64u;

    static GarnetUserClient *withDriver(GarnetDriver *driver, task_t task, bool readOnly = false);

    bool     start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void     stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    void     free(void) APPLE_KEXT_OVERRIDE;
    IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
    IOReturn clientDied(void) APPLE_KEXT_OVERRIDE;

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch, OSObject *target,
                            void *reference) APPLE_KEXT_OVERRIDE;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
                                 IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;

private:
    struct AllocSlot {
        bool                  used { false };
        amdgpu::VRAMAllocation a   {};
    };

    void releaseAllAllocs();

    GarnetDriver *fDriver    { nullptr };
    task_t        fTask      { nullptr };
    IOLock       *fLock      { nullptr };
    bool          fReadOnly  { false };
    AllocSlot     fAllocs[kMaxAllocs] {};
};

#endif /* GarnetUserClient_hpp */
