# Host regressions for RDNA4 discovery and firmware preparation; no GPU access.
CC  := clang
CXX := clang++
BUILD ?= ../build-host-rdna4
SRC := ../src
CPPFLAGS := -I$(SRC) -I$(SRC)/amd -I../hosttest/shim
CXXFLAGS := -std=c++17 -Wall -Wextra -Werror -O1 -g \
  -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
TESTS := $(BUILD)/ipdiscovery_test $(BUILD)/asic_rdna4_test $(BUILD)/fw_loader_test $(BUILD)/gfx_golden_test \
  $(BUILD)/native_display_identity_test $(BUILD)/native_display_peer_test $(BUILD)/native_edid_map_test \
  $(BUILD)/edid_modes_test $(BUILD)/dp_edid_aux_test $(BUILD)/dcn41_modeset_test $(BUILD)/dcn_dsc_hdr_test $(BUILD)/primary_fb_test $(BUILD)/mm_index_lock_test \
  $(BUILD)/dcn_irq_contract_test
TLB83_TEST := $(BUILD)/gfx_tlb83_test
SCANOUT_FULL_TEST := $(BUILD)/scanout_full_test
NATIVE_S2_DAL_TEST := $(BUILD)/native_s2_dal_test
TESTS += $(TLB83_TEST)
TESTS += $(SCANOUT_FULL_TEST)
TESTS += $(NATIVE_S2_DAL_TEST)
TESTS += $(BUILD)/smu_setup_test
TESTS += $(BUILD)/init_gart_test
TESTS += $(BUILD)/mes_resources_test
TESTS += $(BUILD)/gmc_resources_test
TESTS += $(BUILD)/primary_vbl_test
TESTS += $(BUILD)/dcn41_cursor_test
TESTS += $(BUILD)/vmid_pool_test
TESTS += $(BUILD)/dcn41_ddc_sleep_test
TESTS += $(BUILD)/dcn41_ddc_ci_test
TESTS += $(BUILD)/garnet_irq_wait_test
TESTS += $(BUILD)/dcn41_vbl_irq_test
TESTS += $(BUILD)/dcn41_dpms_test
TESTS += $(BUILD)/dcn_hdmi_auto_test
TESTS += $(BUILD)/dcn_secondary_plane_test
TESTS += $(BUILD)/binding_rom_test
TESTS += $(BUILD)/dcn_odm_mst_test
TESTS += $(BUILD)/dcn_multi_display_sim_test
TESTS += $(BUILD)/dcn_hdmi_modeset_test
TESTS += $(BUILD)/dcn_dp_dual_mode_test
TESTS += $(BUILD)/dcn_hdmi_y420_test
TESTS += $(BUILD)/garnet_s3_pm_test
TESTS += $(BUILD)/garnet_baco_test
TESTS += $(BUILD)/garnet_power_policy_test
TESTS += $(BUILD)/dcn41_fams2_test
TESTS += $(BUILD)/dcn41_fams2_mall_test
TESTS += $(BUILD)/dcn41_det_test
TESTS += $(BUILD)/dcn41_atom_test
TESTS += $(BUILD)/dcn41_hpd_test
TESTS += $(BUILD)/webkit_mmap_hook_test
TESTS += $(BUILD)/garnet_gfxoff_guard_test
TESTS += $(BUILD)/garnet_boot_watchdog_test
TESTS += $(BUILD)/garnet_boot_seq_test
TESTS += $(BUILD)/garnet_kcq_reset_test
TESTS += $(BUILD)/garnet_pcie_atomic_test
TESTS += $(BUILD)/sdma_doorbell_test
TESTS += $(BUILD)/vcn_dpg_test
TESTS += $(BUILD)/vcn_ring_test
TESTS += $(BUILD)/jpeg5_ring_test
TESTS += $(BUILD)/dcn41_dmub_boot_test
TESTS += $(BUILD)/dcn41_dml21_test
TESTS += $(BUILD)/dcn41_dml21_soc_test
TESTS += $(BUILD)/dcn41_fams2_runtime_test
TESTS += $(BUILD)/vbios_rom_test
TESTS += $(BUILD)/atom_exec_test
TESTS += $(BUILD)/garnet_timestamp_test
TESTS += $(BUILD)/garnet_trace_ring_test
TESTS += $(BUILD)/garnet_framepath_test
TESTS += $(BUILD)/dcn_audio_test
TESTS += $(BUILD)/dcn_vrr_test
TESTS += $(BUILD)/fw_vfs_loader_test
TESTS += $(BUILD)/syskc_latebind_test
TESTS += $(BUILD)/dcn41_gamma_test
TESTS += $(BUILD)/dcn_hdr_refwhite_test
TESTS += $(BUILD)/sdma_user_ring_test
TESTS += $(BUILD)/kernel_tiers_test
TESTS += $(BUILD)/native_disp_test
TESTS += $(BUILD)/utcl2_fault_test
TESTS += $(BUILD)/vrr_pacing_test
TESTS += $(BUILD)/garnet_instance_table_test
TESTS += $(BUILD)/native_agdc_test
TESTS += $(BUILD)/mes_kern_gfx_test
TESTS += $(BUILD)/smu14_od_layout_test
TESTS += $(BUILD)/garnet_od_v2_test
TESTS += $(BUILD)/garnet_uc_readonly_test
TESTS += $(BUILD)/garnet_fan_control_test
TESTS += $(BUILD)/smu14_fan_ppt_test
TESTS += $(BUILD)/dcn41_uhbr_test
TESTS += $(BUILD)/dcn41_sec_dp_test
TESTS += $(BUILD)/garnet_ioaccel_res_pure_test
TESTS += $(BUILD)/garnet_dma_mapper_pure_test
TESTS += $(BUILD)/display_vm_test
TESTS += $(BUILD)/sdma_tiled_test
TESTS += $(BUILD)/v030_kern_wire_test
TESTS += $(BUILD)/psp_ta_test
TESTS += $(BUILD)/dcn41_hdcp_test
TESTS += $(BUILD)/dcn41_hdcp_hw_test
TESTS += $(BUILD)/gpuvm_shadow_test
TESTS += $(BUILD)/pcie_linkloss_test
TESTS += $(BUILD)/garnet_s5_shutdown_test
TESTS += $(BUILD)/garnet_df_cstate_test
HOST_ARCH := $(shell uname -m)
DML21_DIR := $(SRC)/dcn/dml21
include $(DML21_DIR)/sources.mk
DML21_OBJS := $(patsubst $(DML21_DIR)/src/%.c,$(BUILD)/dml21/%.o,$(DML21_C_SRCS))
DML21_FP_FLAGS := -ffp-contract=off $(if $(filter x86_64 amd64,$(HOST_ARCH)),-msse -msse2 -mno-avx)
SOFTFLOAT_DIR := $(SRC)/dcn/softfloat
include $(SOFTFLOAT_DIR)/sources.mk
ifneq ($(filter x86_64 amd64,$(HOST_ARCH)),)
TESTS += $(BUILD)/dcn41_dml21_softfloat_test
DML21_SF_FLAGS := -msoft-float -mno-sse -mno-mmx -mno-80387 -mno-avx -mno-red-zone \
  -fno-jump-tables -ffp-contract=off -fvisibility=hidden
DML21_SF_OBJS := $(patsubst $(DML21_DIR)/src/%.c,$(BUILD)/dml21-sf/%.o,$(DML21_C_SRCS))
SOFTFLOAT_HOST_OBJS := $(patsubst $(SOFTFLOAT_DIR)/%.c,$(BUILD)/softfloat/%.o,$(SOFTFLOAT_C_SRCS))
endif
PRT_SPARSE_TEST := $(BUILD)/native_prt_sparse_test
EXTENDED_NOARG_TESTS := $(BUILD)/test_gfx12_descriptors \
  $(BUILD)/sdma_gcr_test $(BUILD)/sdma_dcc_test $(BUILD)/native_buffer_test \
  $(BUILD)/gfx_ramtop_test
EXTENDED_ROOT_TESTS := $(BUILD)/native_s1c_test $(BUILD)/native_hostimport_test \
  $(BUILD)/native_ws_open_test \
  $(BUILD)/bootargs_alias_test $(BUILD)/native_dmubcmd_test $(BUILD)/native_dispread_test \
  $(BUILD)/native_g1_test $(BUILD)/native_g2_test $(BUILD)/native_g4_test \
  $(BUILD)/native_g5_test $(BUILD)/native_g6_test $(BUILD)/native_rebar_test \
  $(BUILD)/native_sdmaorder_test $(BUILD)/native_metal_test \
  $(BUILD)/pat_diag_test $(BUILD)/thm_telemetry_test $(BUILD)/garnet_telemetry_test $(BUILD)/garnet_s3_kernel_test \
  $(BUILD)/s3_baco_test $(BUILD)/cold_post_test
DRIVER_SRCS := $(SRC)/GarnetDriverCore.cpp $(SRC)/GarnetDriverBarRebar.cpp \
  $(SRC)/GarnetDriverStages.cpp $(SRC)/GarnetDriverIrq.cpp \
  $(SRC)/GarnetDriverPmS3.cpp $(SRC)/GarnetDriverDiag.cpp
PRIMARY_FB_SRCS := $(SRC)/GarnetPrimaryFbCore.cpp $(SRC)/GarnetPrimaryFbEdidAux.cpp \
  $(SRC)/GarnetPrimaryFbModeset.cpp $(SRC)/GarnetPrimaryFbFams2Pm.cpp \
  $(SRC)/GarnetPrimaryFbVblHpd.cpp $(SRC)/GarnetPrimaryFbCursor.cpp
LIVERASTER_TEST := $(BUILD)/dcn_liveraster_test
LIVERASTER_ARGS := $(SRC)/dcn/dcn.cpp $(SRC)/GarnetDriverCore.cpp
TLB83_ARGS := $(SRC)/amd/gmc_v12_0.cpp $(SRC)/amd/amdgpu_regs.h $(SRC)/GarnetDriverCore.cpp $(SRC)/amd
TLB83_PINNED_SOURCES := $(TLB83_ARGS) $(addprefix $(SRC)/amd/,psp_v14_0.cpp smu_v14_0.cpp \
  sdma_v7_0.cpp amdgpu_init.cpp amdgpu_gart.cpp mes_v12_1.cpp cp_v12_0.cpp rlc_v12_0.cpp compute_test.cpp)
SCANOUT_FULL_ARGS := $(SRC)/dcn/dcn.cpp $(SRC)/GarnetUserClient.cpp

all: $(TESTS) $(PRT_SPARSE_TEST) $(EXTENDED_NOARG_TESTS) $(EXTENDED_ROOT_TESTS) $(LIVERASTER_TEST)
	@set -e; for test in $(filter-out $(TLB83_TEST) $(SCANOUT_FULL_TEST) $(NATIVE_S2_DAL_TEST) $(BUILD)/garnet_gfxoff_guard_test $(BUILD)/dcn41_dmub_boot_test $(BUILD)/fw_vfs_loader_test,$(TESTS)) $(EXTENDED_NOARG_TESTS); do "$$test"; done
	$(NATIVE_S2_DAL_TEST) --behavior
	$(BUILD)/dcn41_dmub_boot_test $(wildcard ../firmware/dcn_4_0_1_dmcub.bin)
	$(BUILD)/fw_vfs_loader_test $(wildcard ../firmware)
	CC="$(CC)" CXX="$(CXX)" python3 test-fw-manifest.py $(wildcard ../firmware)
	$(BUILD)/garnet_gfxoff_guard_test "$(abspath ..)"
	$(TLB83_TEST) $(TLB83_ARGS)
	$(SCANOUT_FULL_TEST) $(SCANOUT_FULL_ARGS)
	$(LIVERASTER_TEST) $(LIVERASTER_ARGS)
	@set -e; root="$(abspath ../../..)"; for test in $(PRT_SPARSE_TEST) $(EXTENDED_ROOT_TESTS); do "$$test" "$$root"; done

$(BUILD):
	mkdir -p $@

$(BUILD)/ipdiscovery_test: ipdiscovery_test.cpp $(SRC)/ipdiscovery.cpp $(SRC)/ipdiscovery.hpp $(SRC)/amd/amdgpu_discovery.cpp $(SRC)/amd/amdgpu_discovery.h $(SRC)/amd/amdgpu_ip.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(filter %.cpp,$^) -o $@

$(BUILD)/vcn_dpg_test: vcn_dpg_test.cpp $(SRC)/amd/vcn_v5_0_0.cpp $(SRC)/amd/vcn_v5_0_0.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(filter %.cpp,$^) -o $@

$(BUILD)/vcn_ring_test: vcn_ring_test.cpp $(SRC)/amd/garnet_vcn_ring.cpp $(SRC)/amd/garnet_vcn_ring.h $(SRC)/amd/garnet_vcn_control_pure.h $(SRC)/amd/garnet_vcn_pstate_guard_pure.h $(SRC)/amd/garnet_power_policy_pure.h $(SRC)/amd/native_open_policy_pure.h $(SRC)/GarnetNativeABI.h $(SRC)/amd/amdgpu_field_defs.h $(SRC)/amd/garnet_native_boot_pure.h $(SRC)/amd/vcn_v5_0_0.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(filter %.cpp,$^) -o $@

$(BUILD)/jpeg5_ring_test: jpeg5_ring_test.cpp $(SRC)/vcn/garnet_jpeg_v5.cpp $(SRC)/vcn/garnet_jpeg_v5.h $(SRC)/vcn/garnet_jpeg_v5_pure.h $(SRC)/amd/garnet_vcn_ring.h ../../garnet-vt/garnet_vt_jpeg_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) -I$(SRC)/vcn -I../../garnet-vt $(CXXFLAGS) $(filter %.cpp,$^) -o $@

$(BUILD)/dcn41_atom_test: dcn41_atom_test.cpp $(SRC)/dcn/dcn41_atom_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) dcn41_atom_test.cpp -o $@

$(BUILD)/vbios_rom_test: vbios_rom_test.cpp $(SRC)/amd/vbios_rom.cpp $(SRC)/amd/vbios_rom.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(filter %.cpp,$^) -o $@

$(BUILD)/atom_exec_test: atom_exec_test.cpp $(SRC)/amd/atom_exec.cpp $(SRC)/amd/atom_exec.h $(SRC)/amd/vbios_rom.cpp $(SRC)/amd/vbios_rom.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(filter %.cpp,$^) -o $@

$(BUILD)/asic_rdna4_test: asic_rdna4_test.cpp $(SRC)/amd/amdgpu_asic.cpp $(SRC)/amd/fw_table.cpp $(SRC)/amd/amdgpu_asic.h $(SRC)/amd/garnet_fw_loader_pure.h $(SRC)/fw/fw_table.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) asic_rdna4_test.cpp $(SRC)/amd/amdgpu_asic.cpp $(SRC)/amd/fw_table.cpp -o $@

$(BUILD)/fw_vfs_loader_test: fw_vfs_loader_test.cpp $(SRC)/amd/amdgpu_asic.cpp $(SRC)/amd/amdgpu_asic.h $(SRC)/amd/garnet_fw_loader_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) fw_vfs_loader_test.cpp $(SRC)/amd/amdgpu_asic.cpp -o $@

$(BUILD)/fw_loader_test: fw_loader_test.cpp $(SRC)/amd/fw_loader.cpp $(SRC)/amd/amdgpu_ucode_extract.cpp $(SRC)/psp.cpp $(SRC)/psp.hpp $(wildcard $(SRC)/amd/*.h ../hosttest/shim/IOKit/*.h) $(SRC)/fw/fw_table.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(filter %.cpp,$^) -o $@

$(BUILD)/dcn41_fams2_test: dcn41_fams2_test.cpp $(SRC)/dcn/dcn41_fams2_pure.h ../../dcn41/dcn41_dmub.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) dcn41_fams2_test.cpp -o $@

$(BUILD)/dml21/%.o: $(DML21_DIR)/src/%.c $(DML21_DIR)/sources.mk Makefile
	@mkdir -p $(dir $@)
	$(CC) -std=c11 $(filter-out -std=c++17 -Wextra -Werror,$(CXXFLAGS)) $(DML21_CPPFLAGS) $(DML21_FP_FLAGS) -MMD -MP -c $< -o $@

$(BUILD)/dml21-adapter.o: $(SRC)/dcn/dml21_adapter/dcn41_dml21_adapter.cpp $(DML21_DIR)/sources.mk Makefile | $(BUILD)
	$(CXX) $(CXXFLAGS) $(DML21_CPPFLAGS) $(DML21_FP_FLAGS) -Wno-missing-field-initializers -MMD -MP -c $< -o $@

$(BUILD)/dcn41_dml21_test: dcn41_dml21_test.cpp dml21-oracle/fixture.h dml21-oracle/expected.h dml21-oracle/expected.inc $(SRC)/dcn/dcn41_dml21_bridge.cpp $(SRC)/dcn/dcn41_dml21_bridge.h $(SRC)/dcn/dcn41_fams2_dml_pure.h $(SRC)/dcn/dcn41_fams2_pure.h $(DML21_DIR)/port/dmub_cmd.h ../../dcn41/dcn41_dmub.h $(SRC)/dcn/dml21_adapter/dcn41_dml21_adapter.h $(BUILD)/dml21-adapter.o $(DML21_OBJS) | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(filter %.cpp %.o,$^) -o $@
$(BUILD)/dcn41_dml21_test: $(SRC)/dcn/dcn41_det_pure.h ../../dcn41/dcn41_allow_ranges.h ../../dcn41/dcn41_regs.h

ifneq ($(filter x86_64 amd64,$(HOST_ARCH)),)
$(BUILD)/dml21-sf/%.o: $(DML21_DIR)/src/%.c $(DML21_DIR)/sources.mk Makefile
	@mkdir -p $(dir $@)
	$(CC) -std=c11 $(filter-out -std=c++17 -Wextra -Werror,$(CXXFLAGS)) $(DML21_CPPFLAGS) $(DML21_SF_FLAGS) -MMD -MP -c $< -o $@

$(BUILD)/dml21-adapter-sf.o: $(SRC)/dcn/dml21_adapter/dcn41_dml21_adapter.cpp $(DML21_DIR)/sources.mk Makefile | $(BUILD)
	$(CXX) $(CXXFLAGS) $(DML21_CPPFLAGS) $(DML21_SF_FLAGS) -Wno-missing-field-initializers -MMD -MP -c $< -o $@

$(BUILD)/softfloat/%.o: $(SOFTFLOAT_DIR)/%.c $(SOFTFLOAT_DIR)/sources.mk Makefile
	@mkdir -p $(dir $@)
	$(CC) -std=c11 $(filter-out -std=c++17 -Wextra -Werror,$(CXXFLAGS)) $(SOFTFLOAT_CPPFLAGS) $(DML21_SF_FLAGS) -MMD -MP -c $< -o $@

$(BUILD)/dml21-bridge-kern.o: $(SRC)/dcn/dcn41_dml21_bridge.cpp $(SRC)/dcn/dcn41_dml21_bridge.h $(SRC)/dcn/dml21_adapter/dcn41_dml21_adapter.h $(wildcard dalshim/*/*.h) Makefile | $(BUILD)
	$(CXX) -Idalshim $(CPPFLAGS) $(CXXFLAGS) -DKERNEL -pthread -MMD -MP -c $< -o $@

$(BUILD)/dcn41_dml21_softfloat_test: dcn41_dml21_test.cpp dml21-oracle/fixture.h dml21-oracle/expected.h dml21-oracle/expected.inc $(SRC)/dcn/dcn41_dml21_bridge.h $(SRC)/dcn/dcn41_fams2_dml_pure.h $(SRC)/dcn/dcn41_fams2_pure.h $(DML21_DIR)/port/dmub_cmd.h ../../dcn41/dcn41_dmub.h $(SRC)/dcn/dml21_adapter/dcn41_dml21_adapter.h $(BUILD)/dml21-bridge-kern.o $(BUILD)/dml21-adapter-sf.o $(DML21_SF_OBJS) $(SOFTFLOAT_HOST_OBJS) | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -DGARNET_DML21_KERNEL_BRIDGE_TEST -pthread $(filter %.cpp %.o,$^) -o $@
$(BUILD)/dcn41_dml21_softfloat_test: $(SRC)/dcn/dcn41_det_pure.h ../../dcn41/dcn41_allow_ranges.h ../../dcn41/dcn41_regs.h
endif

-include $(DML21_OBJS:.o=.d) $(BUILD)/dml21-adapter.d $(DML21_SF_OBJS:.o=.d) $(SOFTFLOAT_HOST_OBJS:.o=.d) $(if $(DML21_SF_OBJS),$(BUILD)/dml21-adapter-sf.d $(BUILD)/dml21-bridge-kern.d)

$(BUILD)/dcn41_dml21_soc_test: dcn41_dml21_soc_test.cpp dml21-oracle/fixture.h $(SRC)/dcn/dcn41_dml21_bridge.cpp $(SRC)/dcn/dcn41_dml21_bridge.h $(SRC)/dcn/dcn41_dml21_soc.cpp $(SRC)/dcn/dcn41_dml21_soc.h $(SRC)/dcn/dcn41_atom_pure.h $(SRC)/amd/smu_dal_pure.h $(SRC)/amd/amdgpu_asic.cpp $(SRC)/dcn/dcn41_mall_pure.h $(BUILD)/dml21-adapter.o $(DML21_OBJS) | $(BUILD)
	$(CXX) $(CPPFLAGS) -I../../dcn41 $(CXXFLAGS) $(filter %.cpp %.o,$^) -o $@

$(BUILD)/dcn41_fams2_runtime_test: dcn41_fams2_runtime_test.cpp dml21-oracle/fixture.h $(SRC)/dcn/dcn41_fams2_runtime_pure.h $(SRC)/dcn/dcn41_dml21_bridge.cpp $(SRC)/dcn/dcn41_dml21_bridge.h $(SRC)/dcn/dcn41_dml21_soc.cpp $(SRC)/dcn/dcn41_dml21_soc.h $(SRC)/dcn/dcn41_fams2_dml_pure.h $(SRC)/dcn/dcn41_fams2_pure.h $(SRC)/dcn/dcn41_det_pure.h $(SRC)/dcn/dcn41_cursor_pure.h $(SRC)/dcn/dcn41_mall_pure.h $(SRC)/amd/garnet_power_policy_pure.h $(SRC)/amd/amdgpu_asic.cpp ../../dcn41/dcn41_allow_ranges.h ../../dcn41/dcn41_regs.h $(BUILD)/dml21-adapter.o $(DML21_OBJS) | $(BUILD)
	$(CXX) $(CPPFLAGS) -I../../dcn41 $(CXXFLAGS) $(filter %.cpp %.o,$^) -o $@

$(BUILD)/dcn41_fams2_mall_test: dcn41_fams2_mall_test.cpp $(SRC)/dcn/dcn41_cursor_pure.h $(SRC)/dcn/dcn41_mall_pure.h $(SRC)/amd/amdgpu_asic.cpp $(SRC)/amd/amdgpu_asic.h $(addprefix ../../dcn41/,dcn41_dmub.h dcn41_dmub.c dcn41_regs.h dcn41_io.h dcn41_core.c dcn41_hubp.c dcn41_allow.c dcn41_allow.h) | $(BUILD)
	$(CXX) $(CPPFLAGS) -I../../dcn41 $(CXXFLAGS) dcn41_fams2_mall_test.cpp $(SRC)/amd/amdgpu_asic.cpp -x c++ ../../dcn41/dcn41_dmub.c ../../dcn41/dcn41_core.c ../../dcn41/dcn41_hubp.c ../../dcn41/dcn41_allow.c -o $@

$(BUILD)/gfx_golden_test: gfx_golden_test.cpp $(SRC)/amd/gfx_v12_0.cpp $(SRC)/amd/amdgpu_asic.cpp $(wildcard $(SRC)/amd/*.h ../hosttest/shim/IOKit/*.h) | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) gfx_golden_test.cpp $(SRC)/amd/amdgpu_asic.cpp -o $@

$(BUILD)/native_display_peer_test: native_display_peer_test.cpp $(SRC)/dcn/display_state_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -pthread native_display_peer_test.cpp -o $@

$(BUILD)/mm_index_lock_test: mm_index_lock_test.cpp $(SRC)/amd/amdgpu_regs.h ../hosttest/shim/IOKit/IOLocks.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -pthread mm_index_lock_test.cpp -o $@

$(BUILD)/native_display_identity_test: native_display_identity_test.cpp $(SRC)/amd/native_display_identity_pure.h $(SRC)/dcn/display_state_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) native_display_identity_test.cpp -o $@

$(BUILD)/native_edid_map_test: native_edid_map_test.cpp $(SRC)/amd/native_edid_map_pure.h $(SRC)/GarnetDisplayOps.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) native_edid_map_test.cpp -o $@

$(BUILD)/edid_modes_test: edid_modes_test.cpp $(SRC)/dcn/edid_modes_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) edid_modes_test.cpp -o $@

$(BUILD)/dp_edid_aux_test: dp_edid_aux_test.cpp $(SRC)/dcn/dp_edid_aux.h $(SRC)/dcn/edid_modes_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) dp_edid_aux_test.cpp -o $@

$(BUILD)/dcn41_modeset_test: dcn41_modeset_test.cpp $(SRC)/dcn/dcn41_modeset.h $(SRC)/dcn/dcn41_uhbr_pure.h $(SRC)/dcn/dcn41_modeset_resize_pure.h $(SRC)/dcn/dcn41_modeset_wait_pure.h $(SRC)/dcn/dcn41_det_pure.h $(SRC)/dcn/dcn41_dml21_bridge.h $(SRC)/dcn/dcn41_hazard_pure.h $(SRC)/dcn/dp_edid_aux.h $(SRC)/dcn/edid_modes_pure.h ../../dcn41/dcn41_allow_ranges.h | $(BUILD)
	$(CXX) $(CPPFLAGS) -I../../dcn41 $(CXXFLAGS) -Wframe-larger-than=2048 dcn41_modeset_test.cpp -o $@

$(BUILD)/dcn41_uhbr_test: dcn41_uhbr_test.cpp $(SRC)/dcn/dcn41_uhbr_pure.h $(SRC)/dcn/dcn41_modeset.h $(SRC)/dcn/dcn_audio_pure.h $(SRC)/dcn/dcn_vrr_pure.h $(SRC)/dcn/dp_edid_aux.h $(SRC)/dcn/edid_modes_pure.h ../../dcn41/dcn41_allow.h ../../dcn41/dcn41_allow.c ../../dcn41/dcn41_allow_ranges.h ../../dcn41/dcn41_dmub.h ../../dcn41/dcn41_dmub.c ../../dcn41/dcn41_core.c $(BUILD)/dcn41_hdmi_frl.o | $(BUILD)
	$(CXX) $(CPPFLAGS) -I../../dcn41 $(CXXFLAGS) -Wframe-larger-than=2048 dcn41_uhbr_test.cpp $(BUILD)/dcn41_hdmi_frl.o -x c++ ../../dcn41/dcn41_allow.c ../../dcn41/dcn41_core.c ../../dcn41/dcn41_dmub.c -o $@

$(BUILD)/dcn41_sec_dp_test: dcn41_sec_dp_test.cpp $(SRC)/dcn/dcn41_sec_dp_pure.h $(SRC)/dcn/dcn41_hdmi_auto_pure.h $(SRC)/dcn/dcn41_hpd_pure.h $(SRC)/dcn/dcn41_uhbr_pure.h $(SRC)/dcn/dcn41_dpms_pure.h $(SRC)/dcn/dcn41_modeset.h $(SRC)/dcn/dp_edid_aux.h $(SRC)/dcn/edid_modes_pure.h ../../dcn41/dcn41_allow.h ../../dcn41/dcn41_allow.c ../../dcn41/dcn41_allow_ranges.h ../../dcn41/dcn41_dmub.h | $(BUILD)
	$(CXX) $(CPPFLAGS) -I$(SRC)/dcn -I../../dcn41 $(CXXFLAGS) -Wframe-larger-than=2048 dcn41_sec_dp_test.cpp -x c++ ../../dcn41/dcn41_allow.c -o $@

$(BUILD)/dcn_dsc_hdr_test: dcn_dsc_hdr_test.cpp $(SRC)/dcn/dcn41_modeset.h $(SRC)/dcn/dcn41_uhbr_pure.h $(SRC)/dcn/dcn41_modeset_resize_pure.h $(SRC)/dcn/dcn41_modeset_wait_pure.h $(SRC)/dcn/dcn41_det_pure.h $(SRC)/dcn/dcn41_dml21_bridge.h $(SRC)/dcn/dcn41_hazard_pure.h $(SRC)/dcn/dp_edid_aux.h $(SRC)/dcn/edid_modes_pure.h ../../dcn41/dcn41_allow_ranges.h | $(BUILD)
	$(CXX) $(CPPFLAGS) -I../../dcn41 $(CXXFLAGS) -Wframe-larger-than=2048 dcn_dsc_hdr_test.cpp -o $@

$(BUILD)/dcn41_cursor_test: dcn41_cursor_test.cpp $(SRC)/dcn/dcn41_cursor_pure.h ../../dcn41/dcn41_allow.h ../../dcn41/dcn41_allow.c ../../dcn41/dcn41_regs.h | $(BUILD)
	$(CXX) $(CPPFLAGS) -I../../dcn41 $(CXXFLAGS) dcn41_cursor_test.cpp -x c++ ../../dcn41/dcn41_allow.c -o $@

$(BUILD)/vmid_pool_test: vmid_pool_test.cpp $(SRC)/amd/rdna4_vmid_pool.h $(SRC)/amd/rdna4_sparse_pt_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) vmid_pool_test.cpp -o $@

$(BUILD)/dcn41_ddc_sleep_test: dcn41_ddc_sleep_test.cpp $(SRC)/dcn/dcn41_ddc_pad_pure.h $(SRC)/amd/rdna4_sleep_pure.h ../../dcn41/dcn41_allow.h ../../dcn41/dcn41_allow.c | $(BUILD)
	$(CXX) $(CPPFLAGS) -I../../dcn41 $(CXXFLAGS) dcn41_ddc_sleep_test.cpp -x c++ ../../dcn41/dcn41_allow.c -o $@

$(BUILD)/dcn41_ddc_ci_test: dcn41_ddc_ci_test.cpp $(SRC)/dcn/dcn41_ddc_ci_pure.h $(SRC)/dcn/dcn_hdr_refwhite_pure.h $(SRC)/dcn/dcn41_gamma_pure.h $(SRC)/GarnetUserClientABI.h $(SRC)/dcn/dispread.h $(SRC)/dcn/dcn41_hazard_pure.h ../../dcn41/dcn41_allow.h ../../dcn41/dcn41_allow.c ../../dcn41/dcn41_allow_ranges.h | $(BUILD)
	$(CXX) $(CPPFLAGS) -I$(SRC)/dcn -I../../dcn41 $(CXXFLAGS) -pthread dcn41_ddc_ci_test.cpp -x c++ ../../dcn41/dcn41_allow.c -o $@

$(BUILD)/garnet_irq_wait_test: garnet_irq_wait_test.cpp $(SRC)/amd/garnet_irq_wait_pure.h $(SRC)/amd/garnet_submit_pure.h $(SRC)/amd/amdgpu_pm4.h $(SRC)/amd/cp_pm4_gfx12.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) garnet_irq_wait_test.cpp -o $@

$(BUILD)/dcn41_vbl_irq_test: dcn41_vbl_irq_test.cpp $(SRC)/dcn/dcn41_vbl_irq_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) dcn41_vbl_irq_test.cpp -o $@

$(BUILD)/dcn41_dpms_test: dcn41_dpms_test.cpp $(SRC)/dcn/dcn41_dpms_pure.h $(SRC)/dcn/dcn_hdmi_y420_pure.h $(SRC)/dcn/dcn41_modeset.h $(SRC)/dcn/dcn41_uhbr_pure.h $(SRC)/dcn/dp_edid_aux.h $(SRC)/dcn/dcn41_ddc_pad_pure.h ../../dcn41/dcn41_allow_ranges.h | $(BUILD)
	$(CXX) $(CPPFLAGS) -I../../dcn41 $(CXXFLAGS) dcn41_dpms_test.cpp -o $@

$(BUILD)/garnet_power_policy_test: garnet_power_policy_test.cpp $(SRC)/amd/garnet_power_policy_pure.h $(SRC)/amd/garnet_compute_power_pure.h $(SRC)/amd/garnet_vcn_control_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) garnet_power_policy_test.cpp -o $@

$(BUILD)/dcn41_det_test: dcn41_det_test.cpp $(SRC)/dcn/dcn41_det_pure.h ../../dcn41/dcn41_allow_ranges.h | $(BUILD)
	$(CXX) $(CPPFLAGS) -I../../dcn41 $(CXXFLAGS) dcn41_det_test.cpp -o $@

$(BUILD)/dcn41_hpd_test: dcn41_hpd_test.cpp $(SRC)/dcn/dcn41_hpd_pure.h $(SRC)/dcn/dcn41_ddc_pad_pure.h $(SRC)/dcn/dcn41_modeset.h $(SRC)/dcn/dp_edid_aux.h ../../dcn41/dcn41_allow.h ../../dcn41/dcn41_allow.c ../../dcn41/dcn41_allow_ranges.h | $(BUILD)
	$(CXX) $(CPPFLAGS) -I../../dcn41 $(CXXFLAGS) -Wframe-larger-than=2048 dcn41_hpd_test.cpp -x c++ ../../dcn41/dcn41_allow.c -o $@

$(BUILD)/webkit_mmap_hook_test: webkit_mmap_hook_test.cpp $(SRC)/webkit_mmap_hook_pure.h $(SRC)/garnet_vfs_guard_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -pthread webkit_mmap_hook_test.cpp -o $@

$(BUILD)/garnet_gfxoff_guard_test: garnet_gfxoff_guard_test.cpp $(SRC)/amd/garnet_gfxoff_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) garnet_gfxoff_guard_test.cpp -o $@

$(BUILD)/garnet_boot_watchdog_test: garnet_boot_watchdog_test.cpp $(SRC)/amd/garnet_boot_watchdog_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) garnet_boot_watchdog_test.cpp -o $@

$(BUILD)/kcq_recover_actual.inc: test-kcq-recover-production.py $(SRC)/amd/garnet_ring_compute.cpp $(SRC)/amd/garnet_ring_gfx.cpp | $(BUILD)
	python3 $< "$@" "$(SRC)/amd/garnet_ring_compute.cpp" "$(SRC)/amd/garnet_ring_gfx.cpp"

$(BUILD)/restart_notify_actual.inc: test-kcq-recover-production.py $(SRC)/amd/garnet_hang_recovery.cpp | $(BUILD)
	python3 $< "$@" "$(SRC)/amd/garnet_hang_recovery.cpp"

$(BUILD)/garnet_kcq_reset_test: garnet_kcq_reset_test.cpp $(BUILD)/kcq_recover_actual.inc $(BUILD)/restart_notify_actual.inc $(SRC)/amd/garnet_submit_pure.h $(SRC)/amd/garnet_telemetry_pure.h $(SRC)/amd/cp_v12_0.cpp $(SRC)/amd/amdgpu_cp.h $(SRC)/amd/amdgpu_mes.h $(SRC)/amd/mes_umq_pure.h $(SRC)/amd/garnet_multisession_pure.h $(SRC)/amd/garnet_hang_recovery_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -I$(BUILD) -DkIOReturnInternalError=kIOReturnError -DkIOReturnNotAttached=kIOReturnNotReady -ffunction-sections -fdata-sections $< $(SRC)/amd/cp_v12_0.cpp -Xlinker $(if $(filter Darwin,$(shell uname -s)),-dead_strip,--gc-sections) -o $@

$(BUILD)/garnet_pcie_atomic_test: garnet_pcie_atomic_test.cpp $(SRC)/amd/garnet_pcie_atomic_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) garnet_pcie_atomic_test.cpp -o $@

$(BUILD)/sdma_doorbell_test: sdma_doorbell_test.cpp $(SRC)/amd/sdma_v7_0.cpp $(SRC)/amd/ih_v7_0.cpp $(SRC)/amd/nbif_v6_3_1.cpp $(SRC)/amd/nbif_v6_3_1.h $(SRC)/amd/amdgpu_sdma.h $(SRC)/amd/amdgpu_ih.h $(SRC)/amd/amdgpu_regs.h $(SRC)/amd/garnet_gfxoff_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -ffunction-sections -fdata-sections $< $(SRC)/amd/sdma_v7_0.cpp $(SRC)/amd/ih_v7_0.cpp $(SRC)/amd/nbif_v6_3_1.cpp -Xlinker $(if $(filter Darwin,$(shell uname -s)),-dead_strip,--gc-sections) -o $@

$(BUILD)/dcn41_dmub_boot_test: dcn41_dmub_boot_test.cpp $(SRC)/dcn/dcn41_dmub_boot_pure.h $(SRC)/amd/amdgpu_ucode_extract.cpp $(SRC)/amd/amdgpu_ucode_extract.h $(SRC)/amd/amdgpu_ucode_psp.h ../../dcn41/dcn41_dmub.h ../../dcn41/dcn41_dmub.c ../../dcn41/dcn41_core.c ../../dcn41/dcn41_allow_ranges.h ../../dcn41/dcn41_regs.h | $(BUILD)
	$(CXX) $(CPPFLAGS) -I../../dcn41 $(CXXFLAGS) dcn41_dmub_boot_test.cpp $(SRC)/amd/amdgpu_ucode_extract.cpp -x c++ ../../dcn41/dcn41_dmub.c ../../dcn41/dcn41_core.c -o $@
$(BUILD)/primary_fb_test: primary_fb_test.cpp $(SRC)/dcn/primary_fb_pure.h $(SRC)/dcn/dcn_audio_pure.h $(SRC)/dcn/edid_modes_pure.h $(SRC)/dcn/display_state_pure.h $(SRC)/amd/rebar_pure.h ../../dcn41/dcn41_allow_ranges.h | $(BUILD)
	$(CXX) $(CPPFLAGS) -I../../dcn41 $(CXXFLAGS) primary_fb_test.cpp -o $@

$(BUILD)/primary_vbl_test: primary_vbl_test.cpp garnet_version_check.h $(PRIMARY_FB_SRCS) $(DRIVER_SRCS) $(SRC)/GarnetDisplayNub.cpp $(SRC)/GarnetNativeABI.h $(SRC)/garnet_sw_vbl_deadline_pure.h $(SRC)/amd/native_disp_pure.h $(SRC)/dcn/dcn41_vbl_irq_pure.h $(SRC)/dcn/dcn_display_pipe_pure.h $(SRC)/dcn/dcn41_fams2_runtime_pure.h $(SRC)/dcn/dcn41_det_pure.h $(SRC)/dcn/primary_fb_pure.h $(SRC)/dcn/edid_modes_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) -I../../dcn41 $(CXXFLAGS) -pthread primary_vbl_test.cpp -o $@

DCN_IRQ_INC := $(BUILD)/dcn_irq_actual.inc
$(DCN_IRQ_INC): $(SRC)/dcn/dcn.cpp | $(BUILD)
	python3 -c 'import sys; from pathlib import Path; s=Path(sys.argv[1]).read_text(); assert "gDcnIrqWriteScope" not in s and "DcnIrqWriteScope" not in s; a=s.index("bool ihEntry("); b=s.index("\n}\n\n// ---- the verbs", a)+3; Path(sys.argv[2]).write_text(s[a:b])' "$<" "$@"

$(BUILD)/dcn_irq_contract_test: dcn_irq_contract_test.cpp $(DCN_IRQ_INC) | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -I$(BUILD) dcn_irq_contract_test.cpp -o $@

$(TLB83_TEST): gfx_tlb83_test.cpp $(TLB83_PINNED_SOURCES) | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -MF $@.d $< -o $@
-include $(TLB83_TEST).d

$(SCANOUT_FULL_TEST): scanout_full_test.cpp $(SRC)/dcn/scanout_full.h $(SRC)/dcn/liveraster.h \
  $(SCANOUT_FULL_ARGS) ../../dcn41/dcn41_core.c ../../dcn41/dcn41_otg.c | $(BUILD)
	$(CXX) $(CPPFLAGS) -I$(SRC)/dcn -I../../dcn41 $(CXXFLAGS) -x c++ $< ../../dcn41/dcn41_core.c ../../dcn41/dcn41_otg.c -o $@

gfx-golden: $(BUILD)/gfx_golden_test
	$<

NATIVE_S2_DAL_SRCS := native_s2_dal_test.cpp $(SRC)/amd/smu_dal.cpp $(SRC)/amd/smu_v14_0.cpp $(SRC)/amd/smu_v14_0_power.cpp $(SRC)/amd/garnet_compute_power.cpp
$(NATIVE_S2_DAL_TEST): $(NATIVE_S2_DAL_SRCS) garnet_version_check.h $(SRC)/GarnetNativeABI.h \
  $(SRC)/dcn/dcn.hpp $(wildcard $(SRC)/amd/*.h dalshim/*/*.h) Makefile | $(BUILD)
	$(CXX) -Idalshim $(CPPFLAGS) $(CXXFLAGS) -pthread $(NATIVE_S2_DAL_SRCS) -o $@

$(BUILD)/smu_setup_actual.inc: test-smu-setup-production.py $(SRC)/amd/smu_v14_0.cpp | $(BUILD)
	python3 $< "$@" "$(SRC)/amd/smu_v14_0.cpp"

$(BUILD)/smu_setup_test: smu_setup_test.cpp $(BUILD)/smu_setup_actual.inc $(SRC)/amd/amdgpu_smu.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -I$(BUILD) $< -o $@

smu-setup: $(BUILD)/smu_setup_test
	$<

$(BUILD)/init_gart_actual.inc: test-init-production.py $(SRC)/amd/amdgpu_init.cpp | $(BUILD)
	python3 $< "$@" "$(SRC)/amd/amdgpu_init.cpp"

$(BUILD)/init_gart_test: init_gart_test.cpp $(BUILD)/init_gart_actual.inc $(SRC)/amd/amdgpu_ip.h $(SRC)/amd/amdgpu_regs.h $(SRC)/amd/amdgpu_psp.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -I$(BUILD) $< -o $@

init-gart: $(BUILD)/init_gart_test
	$<

$(BUILD)/mes_resources_actual.inc: test-mes-production.py $(SRC)/amd/mes_v12_1.cpp | $(BUILD)
	python3 $< "$@" "$(SRC)/amd/mes_v12_1.cpp"

$(BUILD)/mes_resources_test: CXXFLAGS += -pthread
$(BUILD)/mes_resources_test: mes_resources_test.cpp $(BUILD)/mes_resources_actual.inc $(SRC)/amd/cp_v12_0.cpp $(SRC)/amd/amdgpu_doorbell.cpp $(SRC)/amd/amdgpu_doorbell.h $(SRC)/amd/amdgpu_cp.h $(SRC)/amd/amdgpu_mes.h $(SRC)/amd/amdgpu_smu.h $(SRC)/amd/mes_umq_pure.h $(SRC)/amd/rdna4_vmid_pool.h $(SRC)/amd/garnet_native_boot_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -I$(BUILD) -DkIOReturnInternalError=kIOReturnError -DkIOReturnNotAttached=kIOReturnNotReady -ffunction-sections -fdata-sections $< $(SRC)/amd/cp_v12_0.cpp $(SRC)/amd/amdgpu_doorbell.cpp -Xlinker $(if $(filter Darwin,$(shell uname -s)),-dead_strip,--gc-sections) -o $@

mes-resources: $(BUILD)/mes_resources_test
	$<

$(BUILD)/gmc_resources_actual.inc: test-gmc-production.py $(SRC)/amd/gmc_v12_0.cpp | $(BUILD)
	python3 $< "$@" "$(SRC)/amd/gmc_v12_0.cpp"

$(BUILD)/gmc_resources_test: gmc_resources_test.cpp $(BUILD)/gmc_resources_actual.inc $(SRC)/amd/amdgpu_gmc.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -I$(BUILD) $< -o $@

gmc-resources: $(BUILD)/gmc_resources_test
	$<

PTMEM_INC := $(BUILD)/native_ptmem_actual.inc
$(PTMEM_INC): test-native-ptmem-production.py $(SRC)/amd/garnet_submit_internal.hpp | $(BUILD)
	python3 $< "$@" "$(SRC)/amd/garnet_submit_internal.hpp"

$(BUILD)/native_ptmem_production_test: native_ptmem_production_test.cpp $(PTMEM_INC) $(SRC)/amd/garnet_submit_pure.h $(SRC)/amd/garnet_gpuvm_shadow_pure.h $(SRC)/amd/garnet_multisession_pure.h $(SRC)/amd/native_hostimport_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -I$(BUILD) $< -o $@

$(BUILD)/gpuvm_shadow_test: gpuvm_shadow_test.cpp $(PTMEM_INC) $(SRC)/amd/garnet_submit_pure.h $(SRC)/amd/garnet_gpuvm_shadow_pure.h $(SRC)/amd/garnet_multisession_pure.h $(SRC)/amd/native_hostimport_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -I$(BUILD) $< -o $@

$(BUILD)/pcie_linkloss_test: pcie_linkloss_test.cpp $(SRC)/amd/amdgpu_regs.h $(SRC)/amd/garnet_pcie_linkloss_pure.h $(SRC)/amd/amdgpu_ip.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

$(BUILD)/native_large_pt_test: native_large_pt_test.cpp $(SRC)/amd/garnet_submit_pure.h $(SRC)/amd/native_hostimport_pure.h $(SRC)/GarnetNativeABI.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

large-pt: $(BUILD)/native_large_pt_test $(BUILD)/native_ptmem_production_test
	$(BUILD)/native_large_pt_test "$(abspath ../../..)"
	$(BUILD)/native_ptmem_production_test "$(abspath ../../..)" "$(abspath $(PTMEM_INC))"

$(BUILD)/native_systemmemory_test: native_systemmemory_test.cpp $(SRC)/amd/garnet_multisession_pure.h \
  $(SRC)/amd/native_hostimport_pure.h $(SRC)/GarnetNativeABI.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -pthread $< -o $@

system-memory: $(BUILD)/native_systemmemory_test
	$(BUILD)/native_systemmemory_test "$(abspath ../../..)"

$(PRT_SPARSE_TEST): native_prt_sparse_test.cpp $(PTMEM_INC) $(SRC)/amd/garnet_native_boot_pure.h \
  $(SRC)/amd/garnet_submit_pure.h $(SRC)/amd/garnet_gpuvm_shadow_pure.h $(SRC)/amd/native_hostimport_pure.h $(SRC)/amd/garnet_multisession_pure.h \
  $(SRC)/GarnetNativeABI.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -I$(BUILD) $< -o $@

prt-sparse: $(PRT_SPARSE_TEST)
	$(PRT_SPARSE_TEST) "$(abspath ../../..)"

$(BUILD)/test_gfx12_descriptors: test_gfx12_descriptors.cpp | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

$(BUILD)/sdma_gcr_test: sdma_gcr_test.cpp | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

$(BUILD)/sdma_dcc_test: sdma_dcc_test.cpp | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

$(BUILD)/native_buffer_test: native_buffer_test.cpp | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

$(BUILD)/gfx_ramtop_test: gfx_ramtop_test.cpp | $(BUILD)
	$(CXX) $(CPPFLAGS) -I$(SRC)/dcn $(CXXFLAGS) $< -o $@

$(BUILD)/native_g1_test: native_g1_test.cpp | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

$(BUILD)/native_g2_test: native_g2_test.cpp | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

$(BUILD)/native_g4_test: native_g4_test.cpp $(SRC)/amd/garnet_app_policy_pure.h $(SRC)/amd/native_open_policy_pure.h $(SRC)/GarnetNativeABI.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

$(BUILD)/native_g5_test: native_g5_test.cpp | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

$(BUILD)/native_g6_test: native_g6_test.cpp | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

$(BUILD)/native_rebar_test: native_rebar_test.cpp | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

$(BUILD)/native_sdmaorder_test: native_sdmaorder_test.cpp | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

$(BUILD)/native_metal_test: native_metal_test.cpp $(SRC)/amd/native_metal_pure.h $(SRC)/amd/garnet_boot_default_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

$(BUILD)/pat_diag_test: pat_diag_test.cpp $(SRC)/amd/pat_diag_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

$(BUILD)/thm_telemetry_test: thm_telemetry_test.cpp $(SRC)/amd/thm_telemetry_pure.h $(SRC)/amd/amdgpu_ip.h $(SRC)/GarnetMetalOps.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

$(BUILD)/garnet_telemetry_test: garnet_telemetry_test.cpp $(SRC)/amd/garnet_telemetry_pure.h $(SRC)/amd/thm_telemetry_pure.h $(SRC)/amd/garnet_multisession_pure.h $(SRC)/amd/amdgpu_vram.h $(SRC)/GarnetMetalOps.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -pthread $< -o $@

$(BUILD)/garnet_boot_seq_test: garnet_boot_seq_test.cpp $(SRC)/amd/garnet_boot_seq_pure.h $(SRC)/amd/garnet_boot_default_pure.h $(SRC)/amd/garnet_boot_watchdog_pure.h $(SRC)/amd/native_agdc_pure.h $(SRC)/amd/native_disp_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -pthread $< -o $@

$(BUILD)/native_s1c_test: native_s1c_test.cpp $(SRC)/amd/garnet_app_policy_pure.h $(SRC)/amd/garnet_submit_pure.h $(SRC)/GarnetNativeABI.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

$(BUILD)/native_hostimport_test: native_hostimport_test.cpp | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

$(BUILD)/native_agdc_test: native_agdc_test.cpp $(SRC)/amd/native_agdc_pure.h $(SRC)/amd/native_agdc_flow.h $(SRC)/dcn/agdc_types.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

$(BUILD)/native_ws_open_test: native_ws_open_test.cpp $(SRC)/GarnetNativeClient.hpp $(SRC)/GarnetNativeABI.h $(SRC)/amd/native_open_policy_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

$(BUILD)/bootargs_alias_test: bootargs_alias_test.cpp | $(BUILD)
	$(CXX) -DKERNEL -Ibootargs_stub -include $(SRC)/GarnetBootArgs.h $(CXXFLAGS) $< -o $@

$(BUILD)/native_dmubcmd_test: native_dmubcmd_test.cpp ../../dcn41/dcn41_allow.c | $(BUILD)
	$(CXX) $(CPPFLAGS) -I$(SRC)/dcn -I../../dcn41 $(CXXFLAGS) $< -x c++ ../../dcn41/dcn41_allow.c -o $@

$(BUILD)/native_dispread_test: native_dispread_test.cpp ../../dcn41/dcn41_allow.c ../../dcn41/dcn41_dmub.c ../../dcn41/dcn41_core.c | $(BUILD)
	$(CXX) $(CPPFLAGS) -I$(SRC)/dcn -I../../dcn41 $(CXXFLAGS) $< -x c++ ../../dcn41/dcn41_allow.c ../../dcn41/dcn41_dmub.c ../../dcn41/dcn41_core.c -o $@

$(BUILD)/garnet_s3_kernel_test: garnet_s3_kernel_test.cpp $(SRC)/amd/garnet_s3_driver_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -pthread $< -o $@

$(BUILD)/s3_baco_test: s3_baco_test.cpp $(SRC)/amd/garnet_s3_driver_pure.h $(SRC)/amd/garnet_s3_pm_pure.h $(SRC)/amd/garnet_baco_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

$(BUILD)/cold_post_test: cold_post_test.cpp $(SRC)/amd/cold_post.cpp $(SRC)/amd/cold_post.h $(SRC)/amd/cold_post_pure.h $(SRC)/amd/atom_exec.cpp $(SRC)/amd/atom_exec.h $(SRC)/amd/vbios_rom.cpp $(SRC)/amd/vbios_rom.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(filter %.cpp,$^) -o $@

$(BUILD)/dcn_hdmi_auto_test: dcn_hdmi_auto_test.cpp $(SRC)/dcn/dcn41_hdmi_auto_pure.h $(SRC)/dcn/dispread.h $(SRC)/dcn/dispread_flow.h $(SRC)/dcn/dcn41_atom_pure.h $(SRC)/dcn/dcn41_det_pure.h $(SRC)/dcn/dcn41_dpms_pure.h $(SRC)/dcn/edid_modes_pure.h ../../dcn41/dcn41_allow_ranges.h | $(BUILD)
	$(CXX) $(CPPFLAGS) -I$(SRC)/dcn -I../../dcn41 $(CXXFLAGS) dcn_hdmi_auto_test.cpp -o $@

$(BUILD)/dcn_secondary_plane_test: dcn_secondary_plane_test.cpp $(SRC)/dcn/dcn_secondary_plane_pure.h $(SRC)/dcn/dcn41_det_pure.h $(SRC)/dcn/dcn41_hazard_pure.h $(SRC)/dcn/dcn41_modeset.h ../../dcn41/dcn41_allow_ranges.h | $(BUILD)
	$(CXX) $(CPPFLAGS) -I$(SRC)/dcn -I../../dcn41 $(CXXFLAGS) dcn_secondary_plane_test.cpp -o $@

$(BUILD)/binding_rom_test: $(SRC)/dcn/tests/binding_rom_test.cpp $(SRC)/dcn/dcn41_atom_pure.h $(SRC)/dcn/dp_binding.h | $(BUILD)
	$(CXX) $(CPPFLAGS) -I$(SRC)/dcn $(CXXFLAGS) $(SRC)/dcn/tests/binding_rom_test.cpp -o $@

$(BUILD)/dcn_odm_mst_test: dcn_odm_mst_test.cpp $(SRC)/dcn/dcn_odm_mst_pure.h $(SRC)/dcn/dcn41_det_pure.h $(SRC)/dcn/dcn41_mall_pure.h $(SRC)/dcn/dcn41_dml21_bridge.h $(SRC)/dcn/dcn41_modeset.h $(SRC)/amd/amdgpu_asic.cpp $(SRC)/amd/amdgpu_asic.h ../../dcn41/dcn41_allow_ranges.h | $(BUILD)
	$(CXX) $(CPPFLAGS) -I$(SRC)/dcn -I../../dcn41 $(CXXFLAGS) dcn_odm_mst_test.cpp $(SRC)/amd/amdgpu_asic.cpp -o $@

$(BUILD)/dcn_multi_display_sim_test: dcn_multi_display_sim_test.cpp dml21-oracle/fixture.h $(SRC)/dcn/dcn41_dml21_bridge.cpp $(SRC)/dcn/dcn41_dml21_bridge.h $(SRC)/dcn/dcn_odm_mst_pure.h $(SRC)/dcn/dcn41_det_pure.h $(SRC)/dcn/dcn41_mall_pure.h $(SRC)/dcn/dcn_secondary_plane_pure.h $(SRC)/dcn/dcn41_hdmi_auto_pure.h $(SRC)/dcn/dcn41_modeset.h $(SRC)/amd/amdgpu_asic.cpp $(SRC)/amd/amdgpu_asic.h ../../dcn41/dcn41_allow_ranges.h $(BUILD)/dml21-adapter.o $(DML21_OBJS) | $(BUILD)
	$(CXX) $(CPPFLAGS) -I$(SRC)/dcn -I../../dcn41 $(CXXFLAGS) $(filter %.cpp %.o,$^) -o $@

$(BUILD)/dcn41_hdmi_frl.o: ../../dcn41/dcn41_hdmi_frl.c ../../dcn41/dcn41_hdmi_frl.h | $(BUILD)
	$(CC) -std=c11 -I../../dcn41 $(filter-out -std=c++17,$(CXXFLAGS)) -c $< -o $@

$(BUILD)/dcn_hdmi_modeset_test: dcn_hdmi_modeset_test.cpp dml21-oracle/fixture.h $(SRC)/dcn/dcn_hdmi_modeset_pure.h $(SRC)/dcn/dcn_dp_dual_mode_pure.h $(SRC)/dcn/dcn_hdmi_y420_pure.h $(SRC)/dcn/dcn41_hdmi_frl_pure.h ../../dcn41/dcn41_hdmi_frl.h $(SRC)/dcn/dcn41_hdmi_auto_pure.h $(SRC)/dcn/dcn41_dpms_pure.h $(SRC)/dcn/dcn41_modeset.h $(SRC)/dcn/dcn41_modeset_resize_pure.h $(SRC)/dcn/dcn41_det_pure.h $(SRC)/dcn/dcn41_dml21_bridge.cpp $(SRC)/dcn/dcn41_dml21_bridge.h $(SRC)/dcn/edid_modes_pure.h ../../dcn41/dcn41_allow_ranges.h $(BUILD)/dcn41_hdmi_frl.o $(BUILD)/dml21-adapter.o $(DML21_OBJS) | $(BUILD)
	$(CXX) $(CPPFLAGS) -I$(SRC)/dcn -I../../dcn41 $(CXXFLAGS) $(filter %.cpp %.o,$^) -o $@

$(BUILD)/dcn_dp_dual_mode_test: dcn_dp_dual_mode_test.cpp $(SRC)/dcn/dcn_dp_dual_mode_pure.h $(SRC)/dcn/dcn_hdmi_y420_pure.h $(SRC)/dcn/dcn41_hdmi_auto_pure.h $(SRC)/dcn/dcn_hdmi_modeset_pure.h $(SRC)/dcn/primary_fb_pure.h $(SRC)/dcn/dispread.h $(SRC)/dcn/dispread_flow.h $(SRC)/dcn/edid_modes_pure.h ../../dcn41/dcn41_allow_ranges.h $(BUILD)/dcn41_hdmi_frl.o | $(BUILD)
	$(CXX) $(CPPFLAGS) -I$(SRC)/dcn -I../../dcn41 $(CXXFLAGS) $(filter %.cpp %.o,$^) -o $@

$(BUILD)/dcn_hdmi_y420_test: dcn_hdmi_y420_test.cpp dml21-oracle/fixture.h $(SRC)/dcn/dcn_hdmi_y420_pure.h $(SRC)/dcn/dcn_dp_dual_mode_pure.h $(SRC)/dcn/dcn_hdmi_modeset_pure.h $(SRC)/dcn/dcn41_hdmi_auto_pure.h $(SRC)/dcn/dcn41_dpms_pure.h $(SRC)/dcn/dcn41_dml21_bridge.cpp $(SRC)/dcn/dcn41_dml21_bridge.h $(SRC)/dcn/primary_fb_pure.h $(SRC)/dcn/edid_modes_pure.h ../../dcn41/dcn41_allow_ranges.h $(BUILD)/dcn41_hdmi_frl.o $(BUILD)/dml21-adapter.o $(DML21_OBJS) | $(BUILD)
	$(CXX) $(CPPFLAGS) -I$(SRC)/dcn -I../../dcn41 $(CXXFLAGS) $(filter %.cpp %.o,$^) -o $@

$(BUILD)/dcn_hdmi_auto_test $(BUILD)/dcn_hdmi_modeset_test $(BUILD)/dcn_dp_dual_mode_test $(BUILD)/dcn_hdmi_y420_test $(BUILD)/dcn_secondary_plane_test $(BUILD)/dcn_multi_display_sim_test: $(SRC)/dcn/dcn_cold_link_pure.h $(SRC)/dcn/dcn41_sec_dp_pure.h

$(BUILD)/garnet_s3_pm_test: garnet_s3_pm_test.cpp $(SRC)/amd/garnet_s3_pm_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

$(BUILD)/garnet_baco_test: garnet_baco_test.cpp $(SRC)/amd/garnet_baco_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

$(BUILD)/garnet_timestamp_test: garnet_timestamp_test.cpp $(SRC)/amd/garnet_timestamp_pure.h $(SRC)/amd/amdgpu_ip.h $(SRC)/GarnetNativeABI.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

$(BUILD)/garnet_trace_ring_test: garnet_trace_ring_test.cpp $(SRC)/amd/garnet_trace_ring_pure.h $(SRC)/GarnetNativeABI.h $(SRC)/GarnetNativeClient.hpp | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -pthread $< -o $@

$(BUILD)/garnet_framepath_test: garnet_framepath_test.cpp $(SRC)/amd/garnet_framepath_pure.h $(SRC)/amd/garnet_trace_ring_pure.h $(SRC)/GarnetNativeABI.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

$(BUILD)/dcn_audio_test: dcn_audio_test.cpp $(SRC)/dcn/dcn_audio_pure.h $(SRC)/dcn/dcn41_modeset.h $(SRC)/dcn/dp_edid_aux.h $(SRC)/dcn/edid_modes_pure.h ../../dcn41/dcn41_allow_ranges.h | $(BUILD)
	$(CXX) $(CPPFLAGS) -I../../dcn41 $(CXXFLAGS) -Wframe-larger-than=2048 dcn_audio_test.cpp -o $@

$(BUILD)/dcn_vrr_test: dcn_vrr_test.cpp $(SRC)/dcn/dcn_vrr_pure.h $(SRC)/dcn/dcn41_modeset.h $(SRC)/dcn/dp_edid_aux.h $(SRC)/dcn/edid_modes_pure.h ../../dcn41/dcn41_allow_ranges.h $(BUILD)/dcn41_hdmi_frl.o | $(BUILD)
	$(CXX) $(CPPFLAGS) -I../../dcn41 $(CXXFLAGS) -Wframe-larger-than=2048 dcn_vrr_test.cpp $(BUILD)/dcn41_hdmi_frl.o -o $@

$(BUILD)/syskc_latebind_test: syskc_latebind_test.cpp $(SRC)/syskc_latebind_pure.h $(SRC)/GarnetKextLock.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

$(BUILD)/dcn41_gamma_test: dcn41_gamma_test.cpp $(SRC)/dcn/dcn41_gamma_hw.cpp $(SRC)/dcn/dcn41_gamma_hw.hpp $(SRC)/dcn/dcn41_gamma_pure.h ../../dcn41/dcn41_allow.h ../../dcn41/dcn41_allow.c ../../dcn41/dcn41_allow_ranges.h | $(BUILD)
	$(CXX) $(CPPFLAGS) -I$(SRC)/dcn -I../../dcn41 $(CXXFLAGS) dcn41_gamma_test.cpp $(SRC)/dcn/dcn41_gamma_hw.cpp -x c++ ../../dcn41/dcn41_allow.c -lm -o $@

$(BUILD)/dcn_hdr_refwhite_test: dcn_hdr_refwhite_test.cpp $(SRC)/dcn/dcn_hdr_refwhite_pure.h $(SRC)/dcn/dcn41_gamma_pure.h $(SRC)/GarnetUserClientABI.h | $(BUILD)
	$(CXX) $(CPPFLAGS) -I$(SRC)/dcn $(CXXFLAGS) dcn_hdr_refwhite_test.cpp -o $@

$(BUILD)/sdma_user_ring_test: sdma_user_ring_test.cpp $(SRC)/amd/sdma_user_ring.cpp $(SRC)/amd/sdma_user_ring.hpp $(SRC)/amd/sdma_user_ring_pure.h $(SRC)/amd/rdna4_vmid_pool.h $(SRC)/amd/sdma_v7_0.cpp $(SRC)/amd/nbif_v6_3_1.cpp $(SRC)/amd/nbif_v6_3_1.h $(SRC)/amd/amdgpu_sdma.h $(SRC)/amd/amdgpu_regs.h $(SRC)/GarnetNativeABI.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -ffunction-sections -fdata-sections sdma_user_ring_test.cpp $(SRC)/amd/sdma_user_ring.cpp $(SRC)/amd/sdma_v7_0.cpp $(SRC)/amd/nbif_v6_3_1.cpp -Xlinker $(if $(filter Darwin,$(shell uname -s)),-dead_strip,--gc-sections) -o $@

$(BUILD)/kernel_tiers_test: kernel_tiers_test.cpp $(SRC)/amd/timeline_syncobj.cpp $(SRC)/amd/timeline_syncobj.hpp $(SRC)/amd/timeline_syncobj_pure.h $(SRC)/amd/session_seqno_page_pure.h $(SRC)/amd/vram_pressure_pure.h $(SRC)/amd/mes_umq.cpp $(SRC)/amd/mes_umq.hpp $(SRC)/amd/mes_umq_pure.h $(SRC)/amd/garnet_boot_default_pure.h $(SRC)/amd/garnet_submit_pure.h $(SRC)/amd/garnet_vcn_queue_pure.h $(SRC)/amd/cp_pm4_gfx12.h $(SRC)/amd/sq_trap_pure.h $(SRC)/GarnetNativeABI.h $(wildcard dalshim/*/*.h) | $(BUILD)
	$(CXX) -Idalshim $(CPPFLAGS) $(CXXFLAGS) -pthread kernel_tiers_test.cpp $(SRC)/amd/timeline_syncobj.cpp $(SRC)/amd/mes_umq.cpp -o $@

$(BUILD)/native_disp_test: native_disp_test.cpp $(SRC)/amd/native_disp_pure.h $(SRC)/amd/native_disp_flow.h $(SRC)/dcn/dcn41_gamma_pure.h $(SRC)/GarnetMetalOps.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

$(BUILD)/utcl2_fault_test: utcl2_fault_test.cpp $(SRC)/amd/utcl2_fault_pure.h $(SRC)/amd/rdna4_vmid_pool.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) utcl2_fault_test.cpp -o $@

$(BUILD)/vrr_pacing_test: vrr_pacing_test.cpp $(SRC)/dcn/vrr_pacing_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) vrr_pacing_test.cpp -o $@

$(BUILD)/garnet_instance_table_test: garnet_instance_table_test.cpp $(SRC)/amd/garnet_instance_table.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) garnet_instance_table_test.cpp -o $@

$(BUILD)/mes_kern_gfx_test: mes_kern_gfx_test.cpp $(SRC)/amd/mes_kern_gfx_pure.h $(SRC)/amd/garnet_gfxoff_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) mes_kern_gfx_test.cpp -o $@

$(BUILD)/smu14_od_layout_test: smu14_od_layout_test.cpp $(SRC)/amd/smu14_od_pure.h $(SRC)/GarnetSmcOps.h $(SRC)/GarnetMetalOps.h $(SRC)/GarnetUserClientABI.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) smu14_od_layout_test.cpp -o $@

$(BUILD)/garnet_od_v2_test: garnet_od_v2_test.cpp $(SRC)/amd/smu14_od_pure.h $(SRC)/amd/garnet_od_rollback_pure.h $(SRC)/amd/garnet_power_policy_pure.h $(SRC)/amd/garnet_compute_power_pure.h $(SRC)/GarnetUserClientABI.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) garnet_od_v2_test.cpp -o $@

$(BUILD)/garnet_uc_readonly_test: garnet_uc_readonly_test.cpp $(SRC)/garnet_uc_readonly_pure.h $(SRC)/GarnetUserClientABI.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) garnet_uc_readonly_test.cpp -o $@

$(BUILD)/garnet_fan_control_test: garnet_fan_control_test.cpp $(SRC)/amd/garnet_fan_control_pure.h $(SRC)/amd/smu14_od_pure.h $(SRC)/GarnetSmcOps.h $(SRC)/GarnetMetalOps.h $(SRC)/GarnetUserClientABI.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -pthread garnet_fan_control_test.cpp -o $@

$(BUILD)/smu14_fan_ppt_test: smu14_fan_ppt_test.cpp $(SRC)/amd/garnet_fan_control_pure.h $(SRC)/amd/smu14_od_pure.h $(SRC)/GarnetSmcOps.h $(SRC)/GarnetMetalOps.h $(SRC)/GarnetUserClientABI.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) smu14_fan_ppt_test.cpp -o $@

$(BUILD)/garnet_ioaccel_res_pure_test: garnet_ioaccel_res_pure_test.cpp $(SRC)/amd/garnet_ioaccel_offsets_pure.h $(SRC)/amd/garnet_ioaccel_res_pure.h $(SRC)/amd/garnet_boot_default_pure.h $(SRC)/amd/native_open_policy_pure.h $(SRC)/GarnetMetalOps.h $(SRC)/GarnetNativeABI.h $(SRC)/GarnetNativeClient.hpp | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -Wframe-larger-than=2048 garnet_ioaccel_res_pure_test.cpp -o $@

$(BUILD)/garnet_dma_mapper_pure_test: garnet_dma_mapper_pure_test.cpp $(SRC)/amd/garnet_dma_mapper_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) garnet_dma_mapper_pure_test.cpp -o $@

$(LIVERASTER_TEST): dcn_liveraster_test.cpp ../../dcn41/dcn41_core.c ../../dcn41/dcn41_otg.c | $(BUILD)
	$(CXX) $(CPPFLAGS) -I$(SRC)/dcn -I../../dcn41 $(CXXFLAGS) -x c++ $< ../../dcn41/dcn41_core.c ../../dcn41/dcn41_otg.c -o $@

.PHONY: all test gfx-golden smu-setup init-gart mes-resources gmc-resources large-pt system-memory prt-sparse

$(BUILD)/display_vm_test: display_vm_test.cpp $(SRC)/amd/garnet_display_vm_pure.h $(SRC)/amd/rdna4_vmid_pool.h | $(BUILD)
	$(CXX) $(CXXFLAGS) -I$(SRC) $< -o $@

$(BUILD)/sdma_tiled_test: sdma_tiled_test.cpp $(SRC)/amd/sdma_tiled_pure.h | $(BUILD)
	$(CXX) $(CXXFLAGS) -I$(SRC) $< -o $@

$(BUILD)/v030_kern_wire_test: v030_kern_wire_test.cpp $(SRC)/amd/amdgpu_asic.cpp $(SRC)/amd/amdgpu_asic.h $(SRC)/amd/amdgpu_ip_dispatch_pure.h $(SRC)/amd/garnet_vram_slab_bridge_pure.h $(SRC)/amd/garnet_submit_pure.h $(SRC)/amd/rebar_pure.h $(SRC)/amd/rebar_bartest_pure.h $(SRC)/amd/sdma_user_ring_pure.h $(SRC)/amd/session_seqno_page_pure.h $(SRC)/amd/timeline_syncobj_pure.h $(SRC)/amd/vram_pressure_pure.h $(SRC)/dcn/dcn41_mall_pure.h $(SRC)/dcn/dcn_odm_mst_pure.h $(SRC)/garnet_vfs_guard_pure.h $(SRC)/GarnetNativeABI.h $(SRC)/amd/amdgpu_vram.h $(SRC)/amd/amdgpu_ip.h $(SRC)/webkit_mmap_hook_pure.h ../v030/garnet_ip_dispatch_pure.h ../v030/garnet_vram_slab_pure.h ../v030/garnet_webkit_prologue_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) -I$(SRC)/dcn -I../../dcn41 $(CXXFLAGS) v030_kern_wire_test.cpp $(SRC)/amd/amdgpu_asic.cpp -o $@

$(BUILD)/psp_ta_test: psp_ta_test.cpp $(SRC)/amd/psp_ta_pure.h $(SRC)/amd/amdgpu_psp.h $(SRC)/amd/psp_v14_0.cpp $(SRC)/amd/amdgpu_asic.cpp $(SRC)/amd/amdgpu_ucode_psp.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -Wframe-larger-than=2048 -pthread psp_ta_test.cpp $(SRC)/amd/amdgpu_asic.cpp -o $@

$(BUILD)/dcn41_hdcp_test: dcn41_hdcp_test.cpp $(SRC)/dcn/dcn41_hdcp_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -Wframe-larger-than=2048 dcn41_hdcp_test.cpp -o $@

$(BUILD)/dcn41_hdcp_hw_test: dcn41_hdcp_hw_test.cpp $(SRC)/dcn/dcn41_hdcp_hw.cpp $(SRC)/dcn/dcn41_hdcp_hw.hpp $(SRC)/dcn/dcn41_hdcp_hw_pure.h $(SRC)/dcn/dcn41_hdcp_pure.h $(SRC)/amd/psp_ta_pure.h ../../garnet-accel/src/garnetaccel_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) -I$(SRC)/dcn $(CXXFLAGS) -Wframe-larger-than=2048 dcn41_hdcp_hw_test.cpp $(SRC)/dcn/dcn41_hdcp_hw.cpp -o $@

$(BUILD)/garnet_s5_shutdown_test: garnet_s5_shutdown_test.cpp $(SRC)/amd/garnet_s5_shutdown_pure.h $(SRC)/amd/garnet_boot_default_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -Wframe-larger-than=2048 garnet_s5_shutdown_test.cpp -o $@

$(BUILD)/garnet_df_cstate_test: garnet_df_cstate_test.cpp $(SRC)/amd/garnet_df_cstate_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -Wframe-larger-than=2048 garnet_df_cstate_test.cpp -o $@

test: all
