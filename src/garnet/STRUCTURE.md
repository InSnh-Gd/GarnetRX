# `src/garnet` structure

`Garnet.kext` (`org.garnet.driver`) is the standalone RDNA 4 kernel extension for Navi 44 (`gfx1200`) and Navi 48 (`gfx1201`). It links against the register primitives in `../dcn41/` and compiles offline host tests under `tests/` and `src/dcn/tests/`.

## Directory groups by responsibility

### Boot, PCI, late-bind, and IOKit shell (`src/`)

| Files | Responsibilities |
| --- | --- |
| `GarnetDriverCore.cpp`, `GarnetDriver.hpp`, `GarnetDriverInternal.hpp`, `garnet_version.h`, `kmod_info.c` | `GarnetDriver` IOKit lifecycle (`probe`/`start`/`stop`/`free`), watchdog arming, IORegistry publishing, and `garnet.metal.ops` dispatch |
| `GarnetDriverBarRebar.cpp`, `regs.hpp` | PCI BAR0/BAR2/BAR5 mapping, ReBAR/Full-BAR planning, 3-point aperture check, IA32_PAT PA6=WC, PCIe AtomicOp, VFCT validation |
| `GarnetDriverStages.cpp`, `ipdiscovery.cpp`, `psp.cpp` | IP discovery loading (`VRAM_end - 64 KiB`), PSP SOS pre-boot, hardware bring-up ladder, VCN 5.0 boot probe, and S3 cold reinit |
| `GarnetDriverIrq.cpp`, `GarnetDriverPmS3.cpp`, `GarnetDriverDiag.cpp` | Dedicated-workloop MSI/IH draining, S3 and opt-in Runtime PM (`D3hot`/BACO), and root-only `AccelExperiment` diagnostics |
| `GarnetBootSequencer.cpp`, `GarnetAccelLink.cpp`, `GarnetMetalOps.h`, `GarnetDisplayOps.h`, `GarnetKextLock.h`, `GarnetBootArgs.h` | Pure-IOKit `adjustBusy` boot sequencing, byte-identical `GarnetMetalOps` ABI 7, `GarnetDisplayOps` ABI 3, and `GarnetKextLock.h` tables, boot-arg migration shim |
| `syskc_latebind.{hpp,cpp}`, `webkit_mmap_hook.{hpp,cpp}` | Full SIP BootKC `SystemKernelExtensions.kc` symbol resolver and sealed-SSV `_mac_file_check_mmap` MACF hook for WebKit/VT XPC |
| `GarnetNativeClient.{hpp,cpp}`, `GarnetNativeABI.h`, `GarnetUserClient.{hpp,cpp}`, `GarnetUserClientABI.h`, `garnet_uc_readonly_pure.h`, `GarnetAppKey.h` | `'GRNT'` ABI 2.1 user client (selectors `0..58`), WebKit APP selector aliases, root-only diagnostic client (type 0, selectors `0..29`), and unprivileged read-only telemetry client (`'GRTM'`, 9 read-only selectors) |

### Primary and secondary display framebuffers (`src/`)

| Files | Responsibilities |
| --- | --- |
| `GarnetPrimaryFbCore.cpp`, `GarnetPrimaryFramebuffer*.hpp` | `AMDGarnetPrimaryFramebuffer` IOKit lifecycle, mode table, pixel formats, gamma/CLUT, `Garnet,HdrMetaV1`, and `GarnetDisplayDdc` bridge |
| `GarnetPrimaryFbEdidAux.cpp`, `GarnetPrimaryFbModeset.cpp` | Active OTG discovery, DP AUX E-DDC and HDMI I2C/SCDC readback, DP/HDMI hardware modeset, DSC, 8/10-bpc HUBP/CNVC, HDR10, VRR/audio sync |
| `GarnetPrimaryFbFams2Pm.cpp`, `GarnetPrimaryFbCursor.cpp`, `GarnetPrimaryFbVblHpd.cpp` | DML 2.1, FAMS2 v2.1, SubVP, single-pipe DET expansion, dynamic UCLK unpin, DPMS/S3, HW cursor, and lock-isolated VBL/HPD IRQ dispatch |
| `GarnetDisplayGate.cpp`, `GarnetDisplayNub.{hpp,cpp}` | Primary framebuffer lease gate, peer serialization, and dynamic ABI 3 secondary `GarnetDisplayNub` lifecycle |

### DCN 4.01, DML 2.1, DDC/CI, AGDC, and HDA audio (`src/dcn/` and `../dcn41/`)

| Files | Responsibilities |
| --- | --- |
| `dcn.cpp`, `dcn.hpp`, `dcn_internal.hpp`, `dcn_dmub_handoff.cpp`, `dcn_dmub_telemetry.cpp`, `dmubcmd*.h`, `dispread*.h`, `liveraster.h` | DCN 4.01 controller facade, fail-closed VBIOS-to-DAL DMUB firmware handoff, telemetry, and live raster helpers |
| `dcn_display_pipe.{h,cpp}`, `scanout_full.h`, `dcn41_modeset.h`, `dcn_hdmi_modeset.{h,cpp}`, `dcn41_hdmi_auto.{h,cpp}`, `dcn_multihead.{h,cpp}`, `dcn_secondary_plane.{h,cpp}` | DisplayPipe zero-copy VRAM flip engine, VBL/VRR timing, DP/HDMI modeset, automatic dual-display bring-up, ODM/MST, and secondary planes |
| `dcn41_dml21_bridge.{h,cpp}`, `dcn41_dml21_soc.{h,cpp}`, `dcn41_fams2_runtime.{h,cpp}`, `dml21/`, `dml21_adapter/`, `softfloat/` | Kernel-safe softfloat DML 2.1 display-mode solver (Navi 44 and Navi 48 SoC profiles) and FAMS2 v2.1 runtime mailbox orchestration |
| `dcn_vrr.{h,cpp}`, `dcn41_gamma_hw.{hpp,cpp}`, `dcn41_i2c_aux_xfer.{hpp,cpp}`, `GarnetDisplayDdc.{hpp,cpp}`, `dp_*.h`, `agdc_service.{hpp,cpp}`, `agdc_types.h`, `garnet_display_lease.{h,cpp}` | VRR/FreeSync, 3DLUT/shaper/blend gamma HW, DP AUX/I2C/DDC-CI transport, `GarnetAGDC` service, and serialized display lease |
| `dcn_audio.{h,cpp}`, `GarnetAudioRate.h`, `GarnetHDAU.{h,cpp}`, `GarnetHDAUUserClient.{h,cpp}`, `GarnetHDAUABI.h` | DCN 4.01 audio routing, ELD publication, and PCIe HDA controller (`1002:ab40`) CORB/RIRB and cyclic 192 KiB PCM DMA transport |
| `../dcn41/dcn41_*.{h,c}` | Standalone DCN 4.01/4.1.0 register allowlist, HUBP, OTG timing/lock, IRQ decode, and DMUB primitives compiled into `Garnet.kext` |

### AMD silicon engines (`src/amd/` and `src/vcn/`)

| Area | Files |
| --- | --- |
| ASIC, discovery, firmware, VBIOS | `amdgpu_asic.{h,cpp}`, `amdgpu_discovery.{h,cpp}`, `amdgpu_init.{h,cpp}`, `amdgpu_ucode_extract.{h,cpp}`, `fw_loader.{h,cpp}`, `fw_table.cpp`, `fw_vfs_loader.cpp`, `vbios_rom.{h,cpp}`, `atom_exec.{h,cpp}`, `cold_post.{h,cpp}`, `rdna4_log.{h,cpp}`, `garnet_instance_table.h` |
| PSP, SMU, power, telemetry, S3 | `psp_v14_0.cpp`, `smu_v14_0.cpp`, `smu_v14_0_power.cpp`, `smu_dal.{h,cpp}`, `garnet_compute_power.cpp`, `garnet_telemetry.{hpp,cpp}`, `garnet_s3_lifecycle.{hpp,cpp}` |
| GFX12, CP, RLC, IMU, MES, SDMA, IH | `gfx_v12_0.cpp`, `cp_v12_0.cpp`, `cp_pm4_gfx12.h`, `rlc_v12_0.cpp`, `imu_v12_0.cpp`, `ih_v7_0.cpp`, `mes_v12_1.cpp`, `mes_kern_gfx.{hpp,cpp}`, `mes_umq.{hpp,cpp}`, `sdma_v7_0.cpp`, `sdma_user_ring.{hpp,cpp}`, `sdma_dcc.h`, `sdma_gcr.h`, `nbif_v6_3_1.{h,cpp}`, `amdgpu_doorbell.{h,cpp}` |
| GMC, VM, sessions, sync, trace | `gmc_v12_0.cpp`, `gmc_v12_0_vmid.cpp`, `amdgpu_gart.{h,cpp}`, `amdgpu_sysmem.{h,cpp}`, `garnet_vram_alloc.cpp`, `garnet_session_vm.cpp`, `garnet_ring_gfx.cpp`, `garnet_ring_compute.cpp`, `garnet_buffer_ops.cpp`, `garnet_app_policy.cpp`, `garnet_hang_recovery.cpp`, `timeline_syncobj.{hpp,cpp}`, `garnet_trace_ring.{hpp,cpp}`, `native_s1b.{h,cpp}`, `compute_test.{h,cpp}`, `rdna4_vmid_pool.h` |
| VCN 5.0, JPEG 5.0, DisplayPipe | `vcn_v5_0_0.{h,cpp}`, `garnet_vcn_device.{h,cpp}`, `garnet_vcn_ring.{h,cpp}`, `../vcn/garnet_jpeg_v5.{h,cpp}`, `native_disp.{h,cpp}`, `native_display_identity.{h,cpp}` |

## Pure-logic `*_pure.h` headers and host ASan+UBSan tests

Every pure-logic header compiles on host CPU (Linux or macOS) with ASan and UBSan via `make -C src/garnet/tests all`:

| Subsystem | Pure-logic header(s) | Host test file(s) (`tests/` unless noted) |
| --- | --- | --- |
| Boot, late-bind, watchdog, MACF | `syskc_latebind_pure.h`, `webkit_mmap_hook_pure.h`, `garnet_boot_default_pure.h`, `garnet_boot_seq_pure.h`, `garnet_boot_watchdog_pure.h`, `garnet_native_boot_pure.h`, `garnet_latch_pure.h` | `syskc_latebind_test.cpp`, `webkit_mmap_hook_test.cpp`, `garnet_boot_seq_test.cpp`, `garnet_boot_watchdog_test.cpp`, `gmc_resources_test.cpp`, `mes_resources_test.cpp` |
| PCI, ReBAR, PAT, firmware, VBIOS | `rebar_pure.h`, `rebar_bartest_pure.h`, `pat_diag_pure.h`, `garnet_pcie_atomic_pure.h`, `garnet_fw_loader_pure.h`, `cold_post_pure.h`, `ramtop_pure.h` | `native_rebar_test.cpp`, `pat_diag_test.cpp`, `garnet_pcie_atomic_test.cpp`, `fw_vfs_loader_test.cpp`, `test-fw-manifest.py`, `cold_post_test.cpp`, `gfx_ramtop_test.cpp` |
| Power, SMU, GFXOFF, S3, telemetry | `garnet_power_policy_pure.h`, `garnet_compute_power_pure.h`, `garnet_gfxoff_pure.h`, `garnet_baco_pure.h`, `garnet_s3_driver_pure.h`, `garnet_s3_pm_pure.h`, `smu_dal_pure.h`, `garnet_telemetry_pure.h`, `thm_telemetry_pure.h`, `garnet_timestamp_pure.h`, `rdna4_sleep_pure.h` | `garnet_power_policy_test.cpp`, `garnet_gfxoff_guard_test.cpp`, `garnet_baco_test.cpp`, `s3_baco_test.cpp`, `garnet_s3_kernel_test.cpp`, `garnet_s3_pm_test.cpp`, `native_s2_dal_test.cpp`, `garnet_telemetry_test.cpp`, `thm_telemetry_test.cpp`, `garnet_timestamp_test.cpp`, `dcn41_ddc_sleep_test.cpp` |
| VM, submit, MES, SDMA, sync, trace | `garnet_submit_pure.h`, `garnet_multisession_pure.h`, `garnet_hang_recovery_pure.h`, `garnet_irq_wait_pure.h`, `gmc_tlb83_pure.h`, `rdna4_sparse_pt_pure.h`, `utcl2_fault_pure.h`, `mes_kern_gfx_pure.h`, `mes_umq_pure.h`, `sdma_user_ring_pure.h`, `timeline_syncobj_pure.h`, `session_seqno_page_pure.h`, `vram_pressure_pure.h`, `garnet_trace_ring_pure.h` | `native_s1c_test.cpp`, `native_g1_test.cpp`, `native_g2_test.cpp`, `garnet_kcq_reset_test.cpp`, `garnet_irq_wait_test.cpp`, `gfx_tlb83_test.cpp`, `vmid_pool_test.cpp`, `utcl2_fault_test.cpp`, `mes_kern_gfx_test.cpp`, `mes_resources_test.cpp`, `sdma_user_ring_test.cpp`, `kernel_tiers_test.cpp`, `garnet_trace_ring_test.cpp` |
| App policy, Metal ops, host import | `garnet_app_policy_pure.h`, `garnet_app_credit_pure.h`, `native_metal_pure.h`, `native_open_policy_pure.h`, `native_buffer_pure.h`, `native_hostimport_pure.h` | `native_g4_test.cpp`, `native_g5_test.cpp`, `native_g6_test.cpp`, `native_metal_test.cpp`, `native_ws_open_test.cpp`, `native_buffer_test.cpp`, `native_hostimport_test.cpp`, `native_large_pt_test.cpp`, `native_prt_sparse_test.cpp` |
| VCN 5.0 and JPEG 5.0 | `garnet_vcn_control_pure.h`, `garnet_vcn_pstate_guard_pure.h`, `garnet_vcn_queue_pure.h`, `vcn/garnet_jpeg_v5_pure.h` | `vcn_ring_test.cpp`, `vcn_dpg_test.cpp`, `kernel_tiers_test.cpp`, `jpeg5_ring_test.cpp` |
| DCN modeset, EDID, scanout, HDMI/DP | `primary_fb_pure.h`, `dcn_display_pipe_pure.h`, `display_state_pure.h`, `edid_modes_pure.h`, `native_disp_pure.h`, `native_display_identity_pure.h`, `native_edid_map_pure.h`, `native_agdc_pure.h`, `dcn41_modeset_resize_pure.h`, `dcn41_modeset_wait_pure.h`, `dcn41_hazard_pure.h`, `dcn41_uhbr_pure.h`, `dcn41_sec_dp_pure.h`, `dcn41_hdmi_auto_pure.h`, `dcn_hdmi_modeset_pure.h`, `dcn_odm_mst_pure.h`, `dcn_secondary_plane_pure.h`, `dcn41_atom_pure.h` | `primary_fb_test.cpp`, `primary_vbl_test.cpp`, `scanout_full_test.cpp`, `native_display_peer_test.cpp`, `edid_modes_test.cpp`, `native_disp_test.cpp`, `native_display_identity_test.cpp`, `native_edid_map_test.cpp`, `native_agdc_test.cpp`, `dcn41_modeset_test.cpp`, `dcn41_uhbr_test.cpp`, `dcn41_sec_dp_test.cpp`, `dcn_dsc_hdr_test.cpp`, `dcn_hdmi_auto_test.cpp`, `dcn_hdmi_modeset_test.cpp`, `dcn_odm_mst_test.cpp`, `dcn_secondary_plane_test.cpp`, `dcn41_atom_test.cpp`, `src/dcn/tests/binding_rom_test.cpp` |
| DCN DMUB, DML/FAMS2, VRR, DDC, HDA | `dcn41_dmub_boot_pure.h`, `dcn41_det_pure.h`, `dcn41_fams2_pure.h`, `dcn41_fams2_dml_pure.h`, `dcn41_fams2_runtime_pure.h`, `dcn41_mall_pure.h`, `dcn41_dpms_pure.h`, `dcn41_cursor_pure.h`, `dcn41_gamma_pure.h`, `dcn41_hpd_pure.h`, `dcn41_vbl_irq_pure.h`, `dcn41_ddc_ci_pure.h`, `dcn41_ddc_pad_pure.h`, `dcn_vrr_pure.h`, `vrr_pacing_pure.h`, `dcn_audio_pure.h`, `hda_controller_pure.h` | `dcn41_dmub_boot_test.cpp`, `dcn41_det_test.cpp`, `dcn41_fams2_test.cpp`, `dcn41_dml21_test.cpp`, `dcn41_dml21_soc_test.cpp`, `dcn41_fams2_runtime_test.cpp`, `dcn41_fams2_mall_test.cpp`, `dcn41_dpms_test.cpp`, `dcn41_cursor_test.cpp`, `dcn41_gamma_test.cpp`, `dcn41_hpd_test.cpp`, `dcn41_vbl_irq_test.cpp`, `dcn_irq_contract_test.cpp`, `dcn41_ddc_ci_test.cpp`, `dcn41_ddc_sleep_test.cpp`, `dcn_vrr_test.cpp`, `vrr_pacing_test.cpp`, `dcn_audio_test.cpp`, `hda_controller_test.cpp` |

## Building and testing

```sh
make -C src/garnet/tests all
make -C src/garnet all CHIPS="navi48 navi44" MKSDK=/path/to/MacKernelSDK GARNET_BOOTKC_LATEBIND=1 GARNET_EMBED_FW=0
```
