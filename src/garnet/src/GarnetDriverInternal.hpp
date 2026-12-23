//
//  GarnetDriverInternal.hpp — private internal bridge between GarnetDriverCore.cpp
//  and sibling core implementation modules (dcn/dcn_display_pipe.cpp, etc.).
//
#ifndef GarnetDriverInternal_hpp
#define GarnetDriverInternal_hpp

#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <stdint.h>

#include "amd/garnet_boot_watchdog_pure.h"

class IOPCIDevice;

namespace amdgpu {
struct AsicInfo;
struct BringupContext;
}

extern IOLock *gVramMmLock;
extern IOLock *gMmIndexWindowLock;

amdgpu::BringupContext &garnet_bringup_ctx(void);
IOService *garnet_driver_pci(void);
IOService *garnet_driver_for_pci_reg_id_retained(uint64_t pciRegId);
bool       garnet_registry_claim_primary_fb(uint64_t pciRegId, IOService *fb, uint32_t *outIdx);
void       garnet_registry_release_primary_fb(IOService *fb);
IOService *garnet_registry_primary_fb_retained(void);
IOService *garnet_registry_primary_fb_for_pci_retained(uint64_t pciRegId);
IOService *garnet_registry_primary_fb_for_index_retained(uint32_t gpuIdx);
bool       garnet_registry_attach_dcn(uint32_t gpuIdx, void *dcnState);
bool garnet_probe_admit_pci(IOPCIDevice *pci, const char *who,
                            const amdgpu::AsicInfo **outAsic = nullptr,
                            uint16_t *outDevice = nullptr,
                            uint8_t *outRev = nullptr);
bool garnet_arm_boot_watchdog_once(IOService *owner);
bool garnet_recheck_boot_watchdog_after_mount(IOService *owner);
bool garnet_boot_watchdog_is_parked(uint32_t *outCount = nullptr);
// Decides once per boot whether GPU acceleration may be offered. Does VFS I/O; call without locks.
WatchdogAccelGate garnet_watchdog_accel_gate_poll(IOService *owner, uint32_t waitedMs, uint32_t budgetMs);
bool garnet_watchdog_accel_gate_open(void);
bool garnet_park_boot_watchdog_nvram(void);
void garnet_boot_deadline_arm(uint32_t phase);
void garnet_boot_deadline_disarm(void);
uint32_t garnet_boot_deadline_begin_fw_wait(uint32_t defaultBudgetMs);
void garnet_boot_deadline_end_fw_wait(uint32_t nextPhase);

bool     rdna4_vram_read_mm(uint64_t vramOffset, uint32_t *dst, uint32_t dwords);
bool     rdna4_vram_write_mm(uint64_t vramOffset, const uint32_t *src, uint32_t dwords);
void     rdna4_sdmadcc_default(void);
void     rdna4_sdmadcc_reset(void);
bool     rdna4_console_region(uint64_t *off, uint64_t *len, uint32_t *w, uint32_t *h, uint32_t *rowBytes);
bool     rdna4_bar0_write_combined(void);
bool     rdna4_console_write(uint64_t consoleOff, const void *src, size_t len);

#endif /* GarnetDriverInternal_hpp */

