// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Copyright (c) 2026 Geramy Loveless (upstream lemonade-sdk/mac-amdgpu,
//     dext/amdgpu/amdgpu_psp.h @ 99f17badeb85d1596ed0487993d09d05fa812fa5).
// Copyright (c) Advanced Micro Devices, Inc. (Linux amdgpu_psp.h / psp_gfx_if.h).
//
// PSP v14.0.2 / v14.0.3 bootloader, command ring, TMR, TOC, ASD, RL, and
// per-IP firmware loading interface.

#pragma once

#include <stdint.h>

#include "amdgpu_gart.h"
#include "amdgpu_regs.h"
#include "amdgpu_sysmem.h"
#include "psp_ta_pure.h"

namespace amdgpu {

struct GMCContext;

// Zero-STL firmware staging callback passed into psp_load_non_psp_fw / psp_load_dmub_fw.
struct FirmwareLoader {
    void *ctx = nullptr;
    kern_return_t (*fn)(void *ctx, uint32_t fw_type,
                        uint64_t &out_bus_addr, uint32_t &out_size) = nullptr;

    kern_return_t get_payload(uint32_t fw_type,
                              uint64_t &out_bus_addr,
                              uint32_t &out_size) const {
        if (!fn) return kIOReturnUnsupported;
        return fn(ctx, fw_type, out_bus_addr, out_size);
    }
};

struct PSPContext {
    uint64_t fwPriBusAddr = 0;
    uint64_t fwPriVramOff = 0;
    void    *fwPriCPUAddr = nullptr;
    uint64_t fwPriSize    = 0;

    struct PSPSubBin {
        const uint8_t *start_addr = nullptr;
        uint64_t       size_bytes = 0;
        uint32_t       fw_version = 0;
    };
    PSPSubBin sos;
    PSPSubBin sys;
    PSPSubBin kdb;
    PSPSubBin toc;
    PSPSubBin spl;
    PSPSubBin rl;
    PSPSubBin soc_drv;
    PSPSubBin intf_drv;
    PSPSubBin dbg_drv;
    PSPSubBin ras_drv;
    PSPSubBin ipkeymgr_drv;
    PSPSubBin spdm_drv;
    PSPSubBin sys_drv_aux;
    PSPSubBin sos_aux;

    struct ASDContext {
        bool     parsed         = false;
        bool     loaded         = false;
        uint32_t size_bytes     = 0;
        uint32_t fw_version     = 0;
        uint64_t ucode_mc_addr  = 0;
        uint64_t ucode_vram_off = 0;
        uint32_t session_id     = psp_ta::kInvalidTaSessionId;
        uint32_t resp_status    = 0;
    };
    ASDContext asd;

    const uint8_t *sos_fw_blob          = nullptr;
    uint64_t       sos_fw_blob_size     = 0;
    uint32_t       sosFwVersion         = 0;
    bool           firmwareLoadComplete = false;

    const uint8_t *sosFirmware     = nullptr;
    uint64_t       sosFirmwareSize = 0;
    bool           sosAlive        = false;

    bool     runtimeDbRead    = false;
    uint16_t runtimeDbCookie  = 0;
    uint16_t runtimeDbVersion = 0;
    uint32_t bootCfgBitmask   = 0;
    uint32_t scpmStatus       = 0;
    bool     scpmEnabled      = false;

    GARTContext *gart         = nullptr;
    uint64_t     ringBusAddr  = 0;
    uint64_t     ringVramOff  = 0;
    void        *ringCPUAddr  = nullptr;
    uint64_t     ringSize     = 0;
    bool         ringCreated  = false;
    bool         ringUnconfirmed = false;

    uint64_t cmdBusAddr   = 0;
    uint64_t cmdVramOff   = 0;
    void    *cmdCPUAddr   = nullptr;
    uint64_t fenceBusAddr = 0;
    uint64_t fenceVramOff = 0;
    void    *fenceCPUAddr = nullptr;
    uint32_t fenceCounter = 0;

    uint64_t tmrBusAddr = 0;
    void    *tmrCPUAddr = nullptr;
    uint64_t tmrSize    = 0;
    bool     tmrSetUp   = false;

    // Firmware staging arena (VRAM-backed inside [dev.vramBase + 16 MiB, +24 MiB)).
    uint64_t fwBufVRAMOffset = 0;
    uint64_t fwBufBaseMC     = 0;
    uint64_t fwBufSize       = 0;
    uint64_t fwBufBumpOffset = 0;

    SysMem   fwBufSysmem {};
    void    *fwBufSysmemCPU     = nullptr;
    uint64_t fwBufSysmemBusAddr = 0;

    // TMR destination MC address returned by PSP in psp_gfx_resp.fw_addr_{lo,hi}
    // for each loaded PSPGfxFwType (consumed by VCN 5.0.0 boot setup).
    uint64_t tmr_fw_addr_by_type[128] = {};

    // Active Trusted Application (HDCP/DTM/ASD/RAS) session table and policy state.
    psp_ta::TaSessionTable taSessions {};
    const uint8_t         *ta_fw_blob               = nullptr;
    uint64_t               ta_fw_blob_size          = 0;
    bool                   hdcpDisabledByKillSwitch = false;
};

// Subset of enum psp_gfx_fw_type (drivers/gpu/drm/amd/amdgpu/psp_gfx_if.h).
namespace PSPGfxFwType {
    constexpr uint32_t CP_ME                     = 1;
    constexpr uint32_t CP_PFP                    = 2;
    constexpr uint32_t CP_MEC                    = 4;
    constexpr uint32_t RLC_V                     = 7;
    constexpr uint32_t RLC_G                     = 8;
    constexpr uint32_t SDMA0                     = 9;
    constexpr uint32_t SDMA1                     = 10;
    constexpr uint32_t VCN                       = 13;
    constexpr uint32_t SMU                       = 18;
    constexpr uint32_t RLC_RESTORE_LIST_GPM_MEM  = 20;
    constexpr uint32_t RLC_RESTORE_LIST_SRM_MEM  = 21;
    constexpr uint32_t RLC_RESTORE_LIST_SRM_CNTL = 22;
    constexpr uint32_t RLC_P                     = 25;
    constexpr uint32_t RLC_IRAM                  = 26;
    constexpr uint32_t GLOBAL_TAP_DELAYS         = 27;
    constexpr uint32_t SE0_TAP_DELAYS            = 28;
    constexpr uint32_t SE1_TAP_DELAYS            = 29;
    constexpr uint32_t CP_MES                    = 33;
    constexpr uint32_t CP_MES_DATA               = 34;
    constexpr uint32_t MES_STACK                 = 34;
    constexpr uint32_t RLC_DRAM_BOOT             = 48;
    constexpr uint32_t VCN0_RAM                  = 49;
    constexpr uint32_t VCN1_RAM                  = 50;
    constexpr uint32_t DMUB                      = 51;
    constexpr uint32_t VCN1                      = 58;
    constexpr uint32_t SE2_TAP_DELAYS            = 65;
    constexpr uint32_t SE3_TAP_DELAYS            = 66;
    constexpr uint32_t REG_LIST                  = 67;
    constexpr uint32_t IMU_I                     = 68;
    constexpr uint32_t IMU_D                     = 69;
    constexpr uint32_t SDMA_UCODE_TH0            = 71;
    constexpr uint32_t RS64_MES                  = 76;
    constexpr uint32_t RS64_MES_STACK            = 77;
    constexpr uint32_t RS64_KIQ                  = 78;
    constexpr uint32_t RS64_KIQ_STACK            = 79;
    constexpr uint32_t CP_MES_KIQ                = 81;
    constexpr uint32_t MES_KIQ_STACK             = 82;
    constexpr uint32_t RS64_PFP                  = 87;
    constexpr uint32_t RS64_ME                   = 88;
    constexpr uint32_t RS64_MEC                  = 89;
    constexpr uint32_t RS64_PFP_P0               = 90;
    constexpr uint32_t RS64_PFP_P1               = 91;
    constexpr uint32_t RS64_ME_P0                = 92;
    constexpr uint32_t RS64_ME_P1                = 93;
    constexpr uint32_t RS64_MEC_P0               = 94;
    constexpr uint32_t RS64_MEC_P1               = 95;
    constexpr uint32_t RS64_MEC_P2               = 96;
    constexpr uint32_t RS64_MEC_P3               = 97;
}

namespace PSPGfxCmd {
    constexpr uint32_t LOAD_TA               = 1;
    constexpr uint32_t UNLOAD_TA             = 2;
    constexpr uint32_t INVOKE_CMD            = 3;
    constexpr uint32_t LOAD_ASD              = 4;
    constexpr uint32_t SETUP_TMR             = 5;
    constexpr uint32_t LOAD_IP_FW            = 6;
    constexpr uint32_t LOAD_TOC              = 0x20;
    constexpr uint32_t AUTOLOAD_RLC          = 0x21;
    constexpr uint32_t FB_FW_RESERV_ADDR     = 0x50;
    constexpr uint32_t FB_FW_RESERV_EXT_ADDR = 0x51;
}

namespace PSPCtrlCmd {
    constexpr uint32_t INIT_RBI_RING   = 0x00010000u;
    constexpr uint32_t INIT_GPCOM_RING = 0x00020000u;
    constexpr uint32_t DESTROY_RINGS   = 0x00030000u;
}

kern_return_t psp_init(DeviceContext &dev, PSPContext &psp);
kern_return_t psp_read_runtime_db(DeviceContext &dev, PSPContext &psp, uint64_t vram_size_bytes);
kern_return_t psp_parse_sos_microcode(PSPContext &psp, const uint8_t *fw_data, uint64_t fw_size);
kern_return_t psp_load_sos_package(DeviceContext &dev, PSPContext &psp);
void          psp_release(PSPContext &psp);
bool          psp_is_sos_alive(const DeviceContext &dev);
kern_return_t psp_adopt_sos_alive(DeviceContext &dev, PSPContext &psp);
bool          psp_wait_for_bootloader(const DeviceContext &dev);
kern_return_t psp_load_sos(DeviceContext &dev, PSPContext &psp);
kern_return_t psp_bootloader_load_component(DeviceContext &dev, PSPContext &psp,
                                            const uint8_t *bin, uint64_t binSize,
                                            uint32_t bl_cmd);
kern_return_t psp_ring_create(DeviceContext &dev, PSPContext &psp);
kern_return_t psp_ring_destroy(DeviceContext &dev, PSPContext &psp);
kern_return_t psp_setup_tmr(DeviceContext &dev, PSPContext &psp);
kern_return_t psp_load_ip_fw(DeviceContext &dev, PSPContext &psp,
                             uint64_t fwBusAddr, uint32_t fwSize,
                             uint32_t fwType);
kern_return_t psp_query_fw_reservation(DeviceContext &dev, PSPContext &psp);
kern_return_t psp_load_toc_subbin(DeviceContext &dev, PSPContext &psp,
                                  const uint8_t *subBin, uint32_t subSize,
                                  uint32_t *outTmrSize, uint32_t *outRespStatus = nullptr);
kern_return_t psp_rlc_autoload_start(DeviceContext &dev, PSPContext &psp);
kern_return_t psp_rl_load(DeviceContext &dev, PSPContext &psp);
kern_return_t psp_asd_initialize(DeviceContext &dev, PSPContext &psp);
kern_return_t psp_load_non_psp_fw(DeviceContext &dev, PSPContext &psp,
                                  const FirmwareLoader &loader);
kern_return_t psp_load_dmub_fw(DeviceContext &dev, PSPContext &psp,
                               const FirmwareLoader &loader);
kern_return_t psp_fw_buf_stage(DeviceContext &dev, PSPContext &psp,
                               const void *bytes, uint32_t size,
                               uint64_t *outMcAddr);

void          psp_ta_set_hdcp_policy(PSPContext &psp, bool argPresent, uint32_t argValue);
kern_return_t psp_ta_load(DeviceContext &dev, PSPContext &psp,
                          psp_ta::TaFwType fwType,
                          const uint8_t *taContainer, uint64_t taContainerSize,
                          uint64_t shmemBusAddr, uint32_t shmemSize,
                          uint32_t *outSessionId = nullptr,
                          uint32_t *outRespStatus = nullptr);
kern_return_t psp_ta_invoke(DeviceContext &dev, PSPContext &psp,
                            psp_ta::TaFwType fwType, uint32_t taCmdId,
                            const psp_ta::PspGfxBufDesc *extraDescs = nullptr,
                            uint32_t numExtraDescs = 0u,
                            uint32_t *outRespStatus = nullptr);
kern_return_t psp_ta_unload(DeviceContext &dev, PSPContext &psp,
                            psp_ta::TaFwType fwType,
                            uint32_t *outRespStatus = nullptr);
kern_return_t psp_ta_unload_all(DeviceContext &dev, PSPContext &psp);

} // namespace amdgpu
