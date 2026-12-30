# ASan+UBSan offline verification suite for libgarnetopencl over a mock Vulkan 1.4 ICD.
CC := clang
SPIRV_AS := spirv-as
BUILD ?= ../build-host-opencl-tests
VK_INCLUDE ?=

VK_INC_FLAG := $(if $(strip $(VK_INCLUDE)),-I"$(VK_INCLUDE)",)
SANITIZE := -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
CFLAGS := -std=c11 -O1 -g -fPIC -Wall -Wextra -Werror $(SANITIZE) $(VK_INC_FLAG) -I..

LIB_SRCS := \
	../garnet_cl_icd.c \
	../garnet_cl_vk.c \
	../garnet_cl_compiler.c \
	../garnet_cl_runtime.c \
	../garnet_cl_mem.c \
	../garnet_cl_program.c \
	../garnet_cl_optional.c

LIB_HEADERS := \
	../garnet_cl_types.h \
	../garnet_cl_spv_pure.h \
	../garnet_cl_probe_pure.h \
	../garnet_cl_vk.h \
	../garnet_cl_compiler.h \
	../garnet_cl_internal.h

UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
CFLAGS += -D_DARWIN_C_SOURCE
SHLIB_EXT := dylib
SHLIB_FLAGS := -dynamiclib -framework CoreFoundation -framework IOKit -lpthread
TEST_LINK := -L"$(BUILD)" -Wl,-rpath,"$(BUILD)" -lgarnetopencl -lm -lpthread
else
SHLIB_EXT := so
SHLIB_FLAGS := -shared -ldl -lpthread
TEST_LINK := -L"$(BUILD)" -Wl,-rpath,"$(BUILD)" -lgarnetopencl -ldl -lm -lpthread
endif

LIB_OPENCL := $(BUILD)/libgarnetopencl.$(SHLIB_EXT)
MOCK_VK := $(BUILD)/libmock_radv_vk.$(SHLIB_EXT)
SPV_BIN := $(BUILD)/vec_add_scale.spv
SPV_FIXTURES := $(BUILD)/wg_spec.spv $(BUILD)/wg_fixed.spv $(BUILD)/local_args.spv \
	$(BUILD)/ndrange.spv $(BUILD)/offset_spec.spv $(BUILD)/num_groups.spv \
	$(BUILD)/region_only.spv $(BUILD)/reflect.spv $(BUILD)/reflect_refused.spv $(BUILD)/reflect_reqd.spv $(BUILD)/caps.spv $(BUILD)/caps_missing.spv $(BUILD)/reflect_sampler.spv $(BUILD)/reflect_sampler_mask.spv
MOCK_CLSPV := $(BUILD)/mock_clspv.sh
TEST_BIN := $(BUILD)/test-opencl-icd
PROBE_TEST_BIN := $(BUILD)/test-opencl-probe
# The library under test also finds clspv through the environment and PATH; release builds never do.
TEST_DEFS := -DGARNET_OPENCL_TEST_CLSPV_LOOKUP
# Built with the tests but not run by them: they need a real GPU and compiler (see hw/*.c).
HW_CHECK_BIN := $(BUILD)/ndrange-check
HW_FEATURE_BIN := $(BUILD)/feature-check

.PHONY: all test clean

all: test

$(BUILD):
	mkdir -p "$(BUILD)"

$(LIB_OPENCL): $(LIB_SRCS) $(LIB_HEADERS) Makefile | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(TEST_DEFS) -fvisibility=hidden $(LIB_SRCS) $(SHLIB_FLAGS) -o "$@"

$(MOCK_VK): mock_vulkan_icd.c mock_vulkan_log.h Makefile | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -fvisibility=hidden mock_vulkan_icd.c $(SHLIB_FLAGS) -o "$@"

$(BUILD)/%.spv: %.spvasm Makefile | $(BUILD)
	$(SPIRV_AS) --target-env vulkan1.2 $< -o "$@"

$(MOCK_CLSPV): $(SPV_BIN) Makefile | $(BUILD)
	printf '#!/usr/bin/env bash\nset -euo pipefail\nout=""\noffsets=0\nregions=0\nwide=0\nnonuniform=0\nwhile [ $$# -gt 0 ]; do\n  if [ "$$1" = "-o" ]; then out="$$2"; shift 2; else if [ "$$1" = "-global-offset" ]; then offsets=1; fi; if [ "$$1" = "-cl-arm-non-uniform-work-group-size" ]; then regions=1; fi; if [ "$$1" = "-long-vector" ]; then wide=1; fi; if [ "$$1" = "-decorate-nonuniform" ]; then nonuniform=1; fi; shift; fi\ndone\n[ "$$offsets" = 1 ] || { echo "mock clspv: global offsets not enabled"; exit 1; }\n[ "$$regions" = 1 ] || { echo "mock clspv: region offsets not enabled"; exit 1; }\n[ "$$wide" = 1 ] || { echo "mock clspv: 8 and 16-component vectors not enabled"; exit 1; }\n[ "$$nonuniform" = 1 ] || { echo "mock clspv: non-uniform pointer decoration not enabled"; exit 1; }\ncp "%s" "$$out"\n' "$(SPV_BIN)" > "$@"
	chmod 755 "$@"

$(TEST_BIN): test-opencl-icd.c $(LIB_OPENCL) ../garnet_cl_types.h ../garnet_cl_spv_pure.h mock_vulkan_log.h Makefile | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) test-opencl-icd.c $(TEST_LINK) -o "$@"

$(PROBE_TEST_BIN): test-opencl-probe.c ../garnet_cl_compiler.c ../garnet_cl_compiler.h ../garnet_cl_probe_pure.h Makefile | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) test-opencl-probe.c ../garnet_cl_compiler.c -o "$@"

$(HW_CHECK_BIN): hw/ndrange-check.c hw/ndrange_expect.h $(LIB_OPENCL) ../garnet_cl_types.h Makefile | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) hw/ndrange-check.c $(TEST_LINK) -o "$@"

$(HW_FEATURE_BIN): hw/feature-check.c $(LIB_OPENCL) ../garnet_cl_types.h Makefile | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) hw/feature-check.c $(TEST_LINK) -o "$@"

test: $(TEST_BIN) $(PROBE_TEST_BIN) $(HW_CHECK_BIN) $(HW_FEATURE_BIN) $(MOCK_VK) $(SPV_BIN) $(SPV_FIXTURES) $(MOCK_CLSPV)
	"$(PROBE_TEST_BIN)"
	GARNET_OPENCL_VK_ICD="$(MOCK_VK)" \
	GARNET_MOCK_VK_NAME="Garnet Simulated Compute GPU" \
	GARNET_MOCK_VK_CUS="48" \
	GARNET_MOCK_VK_TIMESTAMP_PERIOD_NS="0.4" \
	"$(TEST_BIN)" "$(SPV_BIN)" "$(MOCK_CLSPV)" "$(BUILD)"

clean:
	rm -rf "$(BUILD)"
