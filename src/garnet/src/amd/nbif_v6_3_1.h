// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// NBIF v6.3.1 register offsets, shifts, masks, and programming contracts
// derived from AMD's MIT-licensed Linux kernel headers
// (drivers/gpu/drm/amd/include/asic_reg/nbif/nbif_6_3_1_offset.h,
// nbif_6_3_1_sh_mask.h, and drivers/gpu/drm/amd/amdgpu/nbif_v6_3_1.c;
// Copyright Advanced Micro Devices, Inc.).

#pragma once

#include "amdgpu_regs.h"
#include "amdgpu_log.h"

#define NBIF_LOG(fmt, ...) AMDGPU_LOG("nbif", fmt, ##__VA_ARGS__)

// ---- Register dword offsets and segment base indices (nbif_6_3_1_offset.h) ----

#define regRCC_DEV0_EPF0_RCC_DOORBELL_APER_EN                       0x00c0u
#define regRCC_DEV0_EPF0_RCC_DOORBELL_APER_EN_BASE_IDX              2u

#define regBIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_BASE_HIGH          0x00f3u
#define regBIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_BASE_HIGH_BASE_IDX 2u

#define regBIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_BASE_LOW           0x00f4u
#define regBIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_BASE_LOW_BASE_IDX  2u

#define regBIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_CNTL               0x00f5u
#define regBIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_CNTL_BASE_IDX      2u

#define regBIF_BX_PF0_HDP_REG_COHERENCY_FLUSH_CNTL                  0x00f6u
#define regBIF_BX_PF0_HDP_REG_COHERENCY_FLUSH_CNTL_BASE_IDX         2u

#define regBIF_BX_PF0_HDP_MEM_COHERENCY_FLUSH_CNTL                  0x00f7u
#define regBIF_BX_PF0_HDP_MEM_COHERENCY_FLUSH_CNTL_BASE_IDX         2u

#define regBIF_BX_PF0_HDP_MEM_COHERENCY_FLUSH_ONLY_CNTL             0x00f9u
#define regBIF_BX_PF0_HDP_MEM_COHERENCY_FLUSH_ONLY_CNTL_BASE_IDX    2u

#define regBIF_BX_PF0_HDP_MEM_COHERENCY_INVALIDATE_ONLY_CNTL          0x00fau
#define regBIF_BX_PF0_HDP_MEM_COHERENCY_INVALIDATE_ONLY_CNTL_BASE_IDX 2u

#define regBIF_BX_PF0_GPU_HDP_FLUSH_REQ                             0x0106u
#define regBIF_BX_PF0_GPU_HDP_FLUSH_REQ_BASE_IDX                    2u

#define regBIF_BX_PF0_GPU_HDP_FLUSH_DONE                            0x0107u
#define regBIF_BX_PF0_GPU_HDP_FLUSH_DONE_BASE_IDX                   2u

#define regBIF_BX0_REMAP_HDP_MEM_FLUSH_CNTL                         0x012du
#define regBIF_BX0_REMAP_HDP_MEM_FLUSH_CNTL_BASE_IDX                2u

#define regBIF_BX0_REMAP_HDP_REG_FLUSH_CNTL                         0x012eu
#define regBIF_BX0_REMAP_HDP_REG_FLUSH_CNTL_BASE_IDX                2u

#define regGDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL                       0x01cbu
#define regGDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL_BASE_IDX              2u

#define regGDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL                       0x01cdu
#define regGDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL_BASE_IDX              2u

#define regGDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL                       0x01ceu
#define regGDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL_BASE_IDX              2u

#define regGDC_S2A0_S2A_DOORBELL_ENTRY_4_CTRL                       0x01cfu
#define regGDC_S2A0_S2A_DOORBELL_ENTRY_4_CTRL_BASE_IDX              2u

#define regGDC_S2A0_S2A_DOORBELL_ENTRY_5_CTRL                       0x01d0u
#define regGDC_S2A0_S2A_DOORBELL_ENTRY_5_CTRL_BASE_IDX              2u

#define regRCC_DEV0_EPF2_STRAP2                                     0xd102u
#define regRCC_DEV0_EPF2_STRAP2_BASE_IDX                            5u

// Alternate S2A doorbell entries for NBIO IP >= 7.11.4 (nbif_v6_3_1.c).
#define regGDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL_nbif_4_10             0x4f0aebu
#define regGDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL_nbif_4_10_BASE_IDX    3u

#define regGDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL_nbif_4_10             0x4f0aefu
#define regGDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL_nbif_4_10_BASE_IDX    3u

#define regGDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL_nbif_4_10             0x4f0af1u
#define regGDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL_nbif_4_10_BASE_IDX    3u

// ---- Bitfield shifts and masks (nbif_6_3_1_sh_mask.h) ----

#define RCC_DEV0_EPF0_RCC_DOORBELL_APER_EN__BIF_DOORBELL_APER_EN__SHIFT         0x0u
#define RCC_DEV0_EPF0_RCC_DOORBELL_APER_EN__BIF_DOORBELL_APER_EN_MASK           0x00000001u

#define BIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_BASE_HIGH__DOORBELL_SELFRING_GPA_APER_BASE_HIGH__SHIFT 0x0u
#define BIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_BASE_HIGH__DOORBELL_SELFRING_GPA_APER_BASE_HIGH_MASK   0xFFFFFFFFu

#define BIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_BASE_LOW__DOORBELL_SELFRING_GPA_APER_BASE_LOW__SHIFT   0x0u
#define BIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_BASE_LOW__DOORBELL_SELFRING_GPA_APER_BASE_LOW_MASK     0xFFFFFFFFu

#define BIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_CNTL__DOORBELL_SELFRING_GPA_APER_EN__SHIFT   0x0u
#define BIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_CNTL__DOORBELL_SELFRING_GPA_APER_EN_MASK     0x00000001u
#define BIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_CNTL__DOORBELL_SELFRING_GPA_APER_MODE__SHIFT 0x1u
#define BIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_CNTL__DOORBELL_SELFRING_GPA_APER_MODE_MASK   0x00000002u
#define BIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_CNTL__DOORBELL_SELFRING_GPA_APER_SIZE__SHIFT 0x8u
#define BIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_CNTL__DOORBELL_SELFRING_GPA_APER_SIZE_MASK   0x000FFF00u

#define BIF_BX0_REMAP_HDP_MEM_FLUSH_CNTL__ADDRESS__SHIFT                        0x2u
#define BIF_BX0_REMAP_HDP_MEM_FLUSH_CNTL__ADDRESS_MASK                          0x0007FFFCu
#define BIF_BX0_REMAP_HDP_REG_FLUSH_CNTL__ADDRESS__SHIFT                        0x2u
#define BIF_BX0_REMAP_HDP_REG_FLUSH_CNTL__ADDRESS_MASK                          0x0007FFFCu

#define RCC_DEV0_EPF2_STRAP2__STRAP_NO_SOFT_RESET_DEV0_F2__SHIFT                0x7u
#define RCC_DEV0_EPF2_STRAP2__STRAP_NO_SOFT_RESET_DEV0_F2_MASK                  0x00000080u

// S2A doorbell entry 0 fields.
#define GDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL__S2A_DOORBELL_PORT0_ENABLE__SHIFT                   0x0u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL__S2A_DOORBELL_PORT0_ENABLE_MASK                     0x00000001u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL__S2A_DOORBELL_PORT0_AWID__SHIFT                     0x1u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL__S2A_DOORBELL_PORT0_AWID_MASK                       0x0000003Eu
#define GDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL__S2A_DOORBELL_PORT0_FENCE_ENABLE__SHIFT             0x6u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL__S2A_DOORBELL_PORT0_FENCE_ENABLE_MASK               0x00000040u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL__S2A_DOORBELL_PORT0_RANGE_OFFSET__SHIFT             0x7u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL__S2A_DOORBELL_PORT0_RANGE_OFFSET_MASK               0x0001FF80u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL__S2A_DOORBELL_PORT0_RANGE_SIZE__SHIFT               0x11u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL__S2A_DOORBELL_PORT0_RANGE_SIZE_MASK                 0x01FE0000u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL__S2A_DOORBELL_PORT0_64BIT_SUPPORT_DIS__SHIFT        0x19u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL__S2A_DOORBELL_PORT0_64BIT_SUPPORT_DIS_MASK          0x02000000u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL__S2A_DOORBELL_PORT0_NEED_DEDUCT_RANGE_OFFSET__SHIFT 0x1au
#define GDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL__S2A_DOORBELL_PORT0_NEED_DEDUCT_RANGE_OFFSET_MASK   0x04000000u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL__S2A_DOORBELL_PORT0_DROP_EN__SHIFT                  0x1bu
#define GDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL__S2A_DOORBELL_PORT0_DROP_EN_MASK                    0x08000000u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL__S2A_DOORBELL_PORT0_AWADDR_31_28_VALUE__SHIFT       0x1cu
#define GDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL__S2A_DOORBELL_PORT0_AWADDR_31_28_VALUE_MASK         0xF0000000u

// S2A doorbell entry 2 fields (SDMA routing).
#define GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL__S2A_DOORBELL_PORT2_ENABLE__SHIFT                   0x0u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL__S2A_DOORBELL_PORT2_ENABLE_MASK                     0x00000001u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL__S2A_DOORBELL_PORT2_AWID__SHIFT                     0x1u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL__S2A_DOORBELL_PORT2_AWID_MASK                       0x0000003Eu
#define GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL__S2A_DOORBELL_PORT2_FENCE_ENABLE__SHIFT             0x6u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL__S2A_DOORBELL_PORT2_FENCE_ENABLE_MASK               0x00000040u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL__S2A_DOORBELL_PORT2_RANGE_OFFSET__SHIFT             0x7u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL__S2A_DOORBELL_PORT2_RANGE_OFFSET_MASK               0x0001FF80u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL__S2A_DOORBELL_PORT2_RANGE_SIZE__SHIFT               0x11u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL__S2A_DOORBELL_PORT2_RANGE_SIZE_MASK                 0x01FE0000u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL__S2A_DOORBELL_PORT2_64BIT_SUPPORT_DIS__SHIFT        0x19u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL__S2A_DOORBELL_PORT2_64BIT_SUPPORT_DIS_MASK          0x02000000u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL__S2A_DOORBELL_PORT2_NEED_DEDUCT_RANGE_OFFSET__SHIFT 0x1au
#define GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL__S2A_DOORBELL_PORT2_NEED_DEDUCT_RANGE_OFFSET_MASK   0x04000000u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL__S2A_DOORBELL_PORT2_DROP_EN__SHIFT                  0x1bu
#define GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL__S2A_DOORBELL_PORT2_DROP_EN_MASK                    0x08000000u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL__S2A_DOORBELL_PORT2_AWADDR_31_28_VALUE__SHIFT       0x1cu
#define GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL__S2A_DOORBELL_PORT2_AWADDR_31_28_VALUE_MASK         0xF0000000u

// S2A doorbell entry 3 fields (MES / compute routing).
#define GDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL__S2A_DOORBELL_PORT3_ENABLE__SHIFT                   0x0u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL__S2A_DOORBELL_PORT3_ENABLE_MASK                     0x00000001u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL__S2A_DOORBELL_PORT3_AWID__SHIFT                     0x1u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL__S2A_DOORBELL_PORT3_AWID_MASK                       0x0000003Eu
#define GDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL__S2A_DOORBELL_PORT3_FENCE_ENABLE__SHIFT             0x6u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL__S2A_DOORBELL_PORT3_FENCE_ENABLE_MASK               0x00000040u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL__S2A_DOORBELL_PORT3_RANGE_OFFSET__SHIFT             0x7u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL__S2A_DOORBELL_PORT3_RANGE_OFFSET_MASK               0x0001FF80u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL__S2A_DOORBELL_PORT3_RANGE_SIZE__SHIFT               0x11u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL__S2A_DOORBELL_PORT3_RANGE_SIZE_MASK                 0x01FE0000u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL__S2A_DOORBELL_PORT3_64BIT_SUPPORT_DIS__SHIFT        0x19u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL__S2A_DOORBELL_PORT3_64BIT_SUPPORT_DIS_MASK          0x02000000u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL__S2A_DOORBELL_PORT3_NEED_DEDUCT_RANGE_OFFSET__SHIFT 0x1au
#define GDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL__S2A_DOORBELL_PORT3_NEED_DEDUCT_RANGE_OFFSET_MASK   0x04000000u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL__S2A_DOORBELL_PORT3_DROP_EN__SHIFT                  0x1bu
#define GDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL__S2A_DOORBELL_PORT3_DROP_EN_MASK                    0x08000000u
#define GDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL__S2A_DOORBELL_PORT3_AWADDR_31_28_VALUE__SHIFT       0x1cu
#define GDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL__S2A_DOORBELL_PORT3_AWADDR_31_28_VALUE_MASK         0xF0000000u

// ---- Architectural constants ----

static constexpr uint32_t NBIF_V6_3_1_PAGE_SIZE              = 0x1000u;
static constexpr uint32_t NBIF_V6_3_1_MMIO_REG_HOLE_OFFSET   = 0x80000u - NBIF_V6_3_1_PAGE_SIZE;
static constexpr uint32_t KFD_MMIO_REMAP_HDP_MEM_FLUSH_CNTL  = 0u;
static constexpr uint32_t KFD_MMIO_REMAP_HDP_REG_FLUSH_CNTL  = 4u;
static constexpr uint32_t NBIF_V6_3_1_GC_DOORBELL_ENTRY_0_VALUE = 0x30000007u;
static constexpr uint32_t NBIF_V6_3_1_GC_DOORBELL_ENTRY_3_VALUE = 0x3000000du;
static constexpr uint32_t NBIF_V6_3_1_SDMA0_AWID             = 0xeu;
static constexpr uint32_t NBIF_V6_3_1_SDMA0_AWADDR_31_28     = 0x3u;

namespace amdgpu {

constexpr uint32_t nbif_vcn_doorbell(uint32_t instance) {
    return 0x312u + 8u * instance;
}

constexpr uint32_t nbif_jpeg_doorbell(uint32_t instance) {
    return 0x311u + 8u * instance; // right after the base of the VCN range
}

kern_return_t nbif_v6_3_1_enable_doorbell_aperture(DeviceContext &dev, bool enable);
kern_return_t nbif_v6_3_1_enable_doorbell_selfring_aperture(DeviceContext &dev,
                                                            bool enable,
                                                            uint64_t bar2Phys);
kern_return_t nbif_v6_3_1_gc_doorbell_init(DeviceContext &dev);
kern_return_t nbif_v6_3_1_sdma_doorbell_range(DeviceContext &dev, int instance,
                                              bool useDoorbell, int doorbellIndex,
                                              int doorbellSize);
kern_return_t nbif_v6_3_1_vcn_doorbell_range(DeviceContext &dev, uint32_t instance,
                                             bool useDoorbell);
kern_return_t nbif_v6_3_1_remap_hdp_registers(DeviceContext &dev);
kern_return_t nbif_v6_3_1_init_registers(DeviceContext &dev);
kern_return_t nbif_v6_3_1_doorbell_path_init(DeviceContext &dev, uint64_t bar2Phys);

} // namespace amdgpu
