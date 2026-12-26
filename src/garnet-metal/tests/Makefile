# Host unit and contract regressions for GarnetMetal (runs offline on Linux/macOS; no GPU).
CC := clang
BUILD ?= ../build-host-metal-tests
SRC := ..
KEXT_SRC := ../../garnet/src
REPO_ROOT := ../../..
CFLAGS := -std=c11 -D_GNU_SOURCE -D_DARWIN_C_SOURCE -Wall -Wextra -Werror -O1 -g \
  -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
  -I$(SRC) -I$(KEXT_SRC)
ifneq ($(VK_INCLUDE),)
CFLAGS := -I$(VK_INCLUDE) $(CFLAGS)
endif
LDFLAGS := -lm -ldl -lpthread

PM4_SRCS  := $(SRC)/pm4/gm_pm4_shader_cache.c $(SRC)/pm4/gm_pm4_compute.c $(SRC)/pm4/gm_pm4_ws2d.c $(SRC)/pm4/gm_pm4_blit.c $(SRC)/pm4/gm_pm4_gfx3d.c
PM4_HDRS  := $(SRC)/pm4/gm_pm4_gfx12_defs.h $(SRC)/pm4/gm_pm4_shader_cache.h $(SRC)/pm4/gm_pm4_compute.h $(SRC)/pm4/gm_pm4_ws2d.h $(SRC)/pm4/gm_pm4_blit.h $(SRC)/pm4/gm_pm4_gfx3d.h
PM4_OBJS  := $(addprefix $(BUILD)/core_obj/,$(notdir $(PM4_SRCS:.c=.o)))
CORE_SRCS := $(wildcard $(SRC)/core/gm_*.c) mock_vk_device.c
CORE_OBJS := $(addprefix $(BUILD)/core_obj/,$(notdir $(CORE_SRCS:.c=.o))) $(PM4_OBJS)

CORE_TESTS := \
  test-core-binding-encode \
  test-core-bytes-ring \
  test-core-command-sched \
  test-core-desc-buffer \
  test-core-dispatch-split \
  test-core-draw-dirty \
  test-core-dynamic-render \
  test-core-frame-pacing \
  test-core-hazard \
  test-core-hotpath-wiring \
  test-core-issue21-metal \
  test-core-memory-managed \
  test-core-mlx-wmma \
  test-core-pipeline-core \
  test-core-pipeline-wmma \
  test-core-pretranslate \
  test-core-res-sync \
  test-core-sdma-blit \
  test-core-shader-object \
  test-core-shader-cache \
  test-core-surface-display \
  test-core-timeline-sync \
  test-core-timeline-wait \
  test-core-vk-device

NOARG_TESTS := \
  test-airr-synth \
  test-argscan-incremental \
  test-argument-capacity \
  test-argument-limit-snapshot \
  test-argument-public-sampler \
  test-argument-scan \
  test-argument-summary-owners \
  test-argument-summary-plan \
  test-argument-writer-epochs \
  test-binary-archive \
  test-buffer-trace \
  test-compute-icb \
  test-counters-amp \
  test-depth \
  test-devcaps \
  test-dumpacl \
  test-dynlib-vft \
  test-gather-caps \
  test-glir-bridge \
  test-heap-alloc \
  test-host-display \
  test-host-memory \
  test-host-runtime \
  test-icb-fold \
  test-impcache \
  test-io-residency \
  test-ledger \
  test-logstate \
  test-m2vrt-cutover \
  test-macho-uuid \
  test-mesh-runtime \
  test-mps-wmma \
  test-mtl4-ml \
  test-mtl4-pure \
  test-mtl4-tensor \
  test-null-remap \
  test-null-shape \
  test-occ \
  test-radv-v021 \
  test-rt-accel \
  test-rt-curves \
  test-rt-motion \
  test-rt-runtime \
  test-sparse-metal \
  test-swizzle-placement \
  test-tensor-matrix-pure \
  test-vertex-divisor \
  test-vulkan-mc-audit \
  test-workgroup-spec

SRCDIR_TESTS := \
  test-fencewait \
  test-gate \
  test-gpl \
  test-pipeline-fallback \
  test-vkpool

ASSEMBLED_TESTS := \
  test-cienv \
  test-intfmt \
  test-ioalias \
  test-texdesc

# Host tests that link against the compiled C Core modules (core/gm_*.c).
CORE_LINK_TESTS := \
  $(CORE_TESTS) \
  test-cienv \
  test-compute-icb \
  test-depth \
  test-dumpacl \
  test-fencewait \
  test-gate \
  test-heap-alloc \
  test-host-display \
  test-host-memory \
  test-host-runtime \
  test-icb-fold \
  test-impcache \
  test-intfmt \
  test-ioalias \
  test-ledger \
  test-m2vrt-cutover \
  test-mesh-runtime \
  test-occ \
  test-pipeline-fallback \
  test-texdesc \
  test-vkpool \
  test-workgroup-spec

ALL_C_BINS := $(addprefix $(BUILD)/,$(CORE_TESTS) $(NOARG_TESTS) $(SRCDIR_TESTS) $(ASSEMBLED_TESTS))

all: core pm4 host assembled py

pm4: $(BUILD)/test_pm4_fastpath $(BUILD)/test_pm4_blit $(BUILD)/test_pm4_gfx3d
	"$(abspath $(BUILD))/test_pm4_fastpath"
	"$(abspath $(BUILD))/test_pm4_blit"
	"$(abspath $(BUILD))/test_pm4_gfx3d"

$(BUILD)/test_pm4_fastpath: test_pm4_fastpath.c $(PM4_SRCS) $(PM4_HDRS) | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) test_pm4_fastpath.c $(PM4_SRCS) $(LDFLAGS) -o $@

$(BUILD)/test_pm4_blit: test_pm4_blit.c $(SRC)/pm4/gm_pm4_shader_cache.c $(SRC)/pm4/gm_pm4_blit.c $(SRC)/pm4/gm_pm4_gfx12_defs.h $(SRC)/pm4/gm_pm4_shader_cache.h $(SRC)/pm4/gm_pm4_blit.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) test_pm4_blit.c $(SRC)/pm4/gm_pm4_shader_cache.c $(SRC)/pm4/gm_pm4_blit.c $(LDFLAGS) -o $@

$(BUILD)/test_pm4_gfx3d: test_pm4_gfx3d.c $(PM4_SRCS) $(PM4_HDRS) | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) test_pm4_gfx3d.c $(PM4_SRCS) $(LDFLAGS) -o $@

core: $(addprefix $(BUILD)/,$(CORE_TESTS))
	@set -e; for t in $(CORE_TESTS); do "$(abspath $(BUILD))/$$t"; done

host: $(addprefix $(BUILD)/,$(NOARG_TESTS) $(SRCDIR_TESTS))
	@set -e; root="$(abspath $(REPO_ROOT))"; src="$(abspath $(SRC))"; \
	for t in $(NOARG_TESTS); do (cd "$$root" && "$(abspath $(BUILD))/$$t"); done; \
	for t in $(SRCDIR_TESTS); do (cd "$$src" && "$(abspath $(BUILD))/$$t" "$$src"); done

assembled: $(addprefix $(BUILD)/,$(ASSEMBLED_TESTS) test-gl-surface)
	@set -e; asm="$(abspath $(BUILD))/assembled"; src="$(abspath $(SRC))"; \
	mkdir -p "$$asm"; \
	PYTHONDONTWRITEBYTECODE=1 python3 "$$src/assemble-device.py" "$$src/GarnetDevice.m" --include-dir "$$src" --output "$$asm/GarnetDevice.m"; \
	cp "$$src/garnet_intfmt.h" "$$src/Info.plist" "$$asm/"; \
	for t in $(ASSEMBLED_TESTS); do "$(abspath $(BUILD))/$$t" "$$asm"; done; \
	"$(abspath $(BUILD))/test-gl-surface" "$$asm/GarnetDevice.m" "$$src"

py:
	PYTHONDONTWRITEBYTECODE=1 python3 -m unittest test-validation-runner.py
	PYTHONDONTWRITEBYTECODE=1 python3 test-reflection-trim.py
	PYTHONDONTWRITEBYTECODE=1 python3 test-nocopy-completion-production.py
	PYTHONDONTWRITEBYTECODE=1 python3 test-present-analysis.py
	PYTHONDONTWRITEBYTECODE=1 python3 $(REPO_ROOT)/tools/rdna4/check-objc-direct.py $(SRC)
	bash test-windowserver-shader-recovery.sh

$(BUILD) $(BUILD)/core_obj:
	mkdir -p $@

$(BUILD)/core_obj/%.o: $(SRC)/core/%.c | $(BUILD)/core_obj
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(BUILD)/core_obj/%.o: $(SRC)/pm4/%.c | $(BUILD)/core_obj
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(BUILD)/core_obj/mock_vk_device.o: mock_vk_device.c | $(BUILD)/core_obj
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(addprefix $(BUILD)/,$(CORE_LINK_TESTS)): $(BUILD)/%: %.c $(CORE_OBJS) | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $< $(CORE_OBJS) $(LDFLAGS) -o $@

$(BUILD)/%: %.c | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $< $(LDFLAGS) -o $@

RT_SBT_SHADERS := $(addprefix $(BUILD)/rt-sbt-smoke.,rgen.spv rcall.spv rmiss.spv rint.spv rahit.spv rchit.spv)
RT_TRIANGLE_SHADERS := $(addprefix $(BUILD)/rt-sbt-smoke.triangle.,rmiss.spv rchit.spv)

vulkan: rt-sbt metal4-pool

rt-sbt: $(BUILD)/test-rt-sbt-vulkan $(RT_SBT_SHADERS)
	"$<" $(foreach shader,$(RT_SBT_SHADERS),"$(shader)")

rt-air-raygen: $(BUILD)/test-rt-sbt-vulkan $(wordlist 2,6,$(RT_SBT_SHADERS))
	"$<" "$(AIR_RAYGEN)" $(foreach shader,$(wordlist 2,6,$(RT_SBT_SHADERS)),"$(shader)") --air

rt-air-triangle: $(BUILD)/test-rt-sbt-vulkan $(RT_TRIANGLE_SHADERS)
	"$<" "$(AIR_RAYGEN)" $(foreach shader,$(RT_TRIANGLE_SHADERS),"$(shader)") --triangle

rt-air-multi: $(BUILD)/test-rt-sbt-vulkan
	"$<" "$(AIR_RAYGEN)" --multi

rt-air-anyhit: $(BUILD)/test-rt-sbt-vulkan
	"$<" "$(AIR_RAYGEN)" "$(AIR_ANYHIT)" --air-anyhit

rt-air-procedural: $(BUILD)/test-rt-sbt-vulkan
	"$<" "$(AIR_RAYGEN)" "$(AIR_INTERSECTION)" --air-procedural

rt-air-callable: $(BUILD)/test-rt-sbt-vulkan $(BUILD)/rt-sbt-smoke.callable.rgen.spv
	"$<" "$(BUILD)/rt-sbt-smoke.callable.rgen.spv" "$(AIR_CALLABLE)" --air-callable

metal4-pool: $(BUILD)/test-metal4-pool-vulkan
	"$<"

metal4-tensor: $(BUILD)/test-mtl4-tensor
	"$<"

$(BUILD)/test-metal4-pool-vulkan $(BUILD)/test-rt-sbt-vulkan: LDFLAGS += -lvulkan
$(BUILD)/test-metal4-pool-vulkan: ../garnet_mtl4_pool.h ../garnet_mtl4_pure.h ../garnet_mtl4_counter.h
$(BUILD)/test-rt-sbt-vulkan: ../garnet_rt_sbt.h ../garnet_rt_triangle_pipeline.h ../garnet_rt_triangle_spv.h
$(BUILD)/test-mtl4-ml: ../garnet_mtl4_ml_pure.h ../garnet_mtl4_pure.h ../garnet_tensor_pure.h
$(BUILD)/test-compute-icb: ../garnet_icb_abi.h ../garnet_icb_expand.h ../garnet_dgc_pure.h
$(BUILD)/test-icb-fold: ../garnet_icb_abi.h
$(BUILD)/test-mtl4-tensor: ../garnet_tensor_pure.h
$(BUILD)/test-logstate: ../garnet_logstate_pure.h ../garnet_m2vrt_bind.h
$(BUILD)/test-m2vrt-cutover: ../garnet_m2vrt.h ../garnet_m2vrt_loader.h ../garnet_m2vrt_bind.h
$(BUILD)/test-tensor-matrix-pure: ../garnet_tensor_matrix_pure.h ../garnet_devcaps.h
$(BUILD)/test-radv-v021: ../garnet_radv_v021_pure.h ../garnet_mtl4_pure.h ../garnet_m2vrt_bind.h
$(BUILD)/test-airr-synth: ../garnet_airr_synth.h

$(BUILD)/rt-sbt-smoke.%.spv: rt-sbt-smoke.% | $(BUILD)
	glslangValidator -V --target-env vulkan1.2 "$<" -o "$@"
	spirv-val --target-env vulkan1.2 "$@"

video-device: $(BUILD)/test-video-device
	$(BUILD)/test-video-device

$(BUILD)/test-video-device: test-video-device.c $(SRC)/garnet_gate.h $(SRC)/garnet_video_plan.h $(SRC)/garnet_video_device.h \
    ../../garnet-vt/garnet_vt_surface_layout.h ../../garnet-vt/garnet_vt_import.c ../../garnet-vt/garnet_vt_import.h \
    ../../garnet-vt/garnet_vt_device.c ../../garnet-vt/garnet_vt_device.h ../../garnet-vt/garnet_vt_session.c \
    ../../garnet-vt/garnet_vt_session.h ../../garnet-vt/garnet_vt_nal.c ../../garnet-vt/garnet_vt_nal.h \
    ../../garnet-vt/garnet_vt_h264.c ../../garnet-vt/garnet_vt_h264.h ../../garnet-vt/garnet_vt_rbsp.h \
    ../../garnet-vt/garnet_vt_h265.c ../../garnet-vt/garnet_vt_h265.h \
    ../../garnet-vt/garnet_vt_h264_encode.c ../../garnet-vt/garnet_vt_h264_encode.h \
    ../../garnet-vt/garnet_vt_h265_encode.c ../../garnet-vt/garnet_vt_h265_encode.h \
    ../../garnet-vt/garnet_vt_av1_encode.c ../../garnet-vt/garnet_vt_av1_encode.h \
    ../../garnet-vt/garnet_vt_vp9.c ../../garnet-vt/garnet_vt_vp9.h \
    ../../garnet-vt/garnet_vt_images.c ../../garnet-vt/garnet_vt_images.h \
    ../../garnet-vt/garnet_vt_av1.c ../../garnet-vt/garnet_vt_av1.h ../../garnet-vt/garnet_vt_av1_bits.h \
    ../../garnet-vt/garnet_vt_av1_decode.c ../../garnet-vt/garnet_vt_av1_decode.h | $(BUILD)
	$(CC) $(CFLAGS) $(if $(VIDEO_VK_INCLUDE),-I$(VIDEO_VK_INCLUDE)) $(filter %.c,$^) $(LDFLAGS) -o $@

clean:
	rm -rf $(BUILD)

.DELETE_ON_ERROR:
.PHONY: all core pm4 host assembled py video-device clean vulkan rt-sbt rt-air-raygen rt-air-triangle rt-air-multi rt-air-anyhit rt-air-procedural rt-air-callable metal4-pool metal4-tensor
