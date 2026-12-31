# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet Contributors.
#
# Build and verify GarnetAccel.kext (default AuxKC mode or GARNET_BOOTKC_LATEBIND=1).

UNAME_S := $(shell uname -s)
BUILD   ?= build
SIGN    ?= $(if $(filter Darwin,$(UNAME_S)),1,0)
GARNET_BOOTKC_LATEBIND ?= 0
GARNET_BUILD_UUID      ?= 00000000000000000000000000000000
RDNA4_RELEASE          ?= 0

KEXT_CC  ?= clang
KEXT_CXX ?= clang++
HOST_CXX ?= clang++
PYTHON   ?= python3
GARNET_NM ?= $(if $(filter Darwin,$(UNAME_S)),nm,llvm-nm)

LAYOUT_DIR ?= ../../tools/ioaccel-layout
GARNET_LAYOUT_OUT ?= $(LAYOUT_DIR)/layout-out

KEXT_NAME := GarnetAccel
KEXT      := $(BUILD)/$(KEXT_NAME).kext
BIN       := $(KEXT)/Contents/MacOS/$(KEXT_NAME)
PLIST     := $(KEXT)/Contents/Info.plist
GEN_DIR   := $(BUILD)/gen
OBJ_DIR   := $(BUILD)/obj
HOST_GATE := $(BUILD)/layout_gate_host

# Linker flags: Linux cross-builds require a cctools-port ld64 supporting -kext.
KEXT_LD_FLAGS := $(if $(KEXT_LD),-fuse-ld=$(KEXT_LD),)

LIBKMOD_DIR := $(firstword $(foreach d,$(MKSDK)/Library/universal $(MKSDK)/Library/x86_64 $(MKSDK)/Library/Frameworks/Kernel.framework/Versions/A/Libraries,$(if $(wildcard $(d)/libkmod.a),$(d),)))
LIBKMOD_A   := $(if $(LIBKMOD_DIR),$(wildcard $(LIBKMOD_DIR)/libkmod.a),)
LIBKMODPP_A := $(if $(LIBKMOD_DIR),$(wildcard $(LIBKMOD_DIR)/libkmodc++.a),)
KMOD_LIBS   := $(if $(LIBKMOD_A),-L$(LIBKMOD_DIR) -lkmod $(if $(LIBKMODPP_A),-lkmodc++,),)

COMMON_KEXT_FLAGS := \
	-target x86_64-apple-macos11.0 \
	-arch x86_64 \
	-mmacosx-version-min=11.0 \
	-nostdinc \
	-I$(MKSDK)/Headers \
	-Isrc \
	-I../garnet/src \
	-Os \
	-mkernel \
	-fno-builtin \
	-fno-common \
	-fno-stack-protector \
	-fno-jump-tables \
	-mno-sse -mno-sse2 -mno-mmx -mno-80387 -mno-3dnow -mno-avx -mno-red-zone -msoft-float \
	-Wframe-larger-than=3072 -Werror=frame-larger-than \
	-D_FORTIFY_SOURCE=0 \
	-DAPPLE -DNeXT -DDRIVER_PRIVATE -DKERNEL -DKERNEL_PRIVATE \
	-DGARNET_BOOTKC_LATEBIND=$(GARNET_BOOTKC_LATEBIND) \
	-DGARNET_BUILD_UUID_STR=\"$(GARNET_BUILD_UUID)\" \
	-Wall -Wextra

KEXT_CFLAGS := $(COMMON_KEXT_FLAGS) -std=c11

KEXT_CXXFLAGS := $(COMMON_KEXT_FLAGS) \
	-std=c++17 \
	-fapple-kext \
	-fcheck-new \
	-fno-c++-static-destructors \
	-fno-exceptions \
	-fno-rtti \
	-include src/GarnetBootArgs.h \
	-Wno-inconsistent-missing-override \
	-Wno-overloaded-virtual \
	-Wno-mismatched-tags

ifeq ($(GARNET_BOOTKC_LATEBIND),1)
OBJS := $(OBJ_DIR)/kmod_info.o $(OBJ_DIR)/accel_latebind.o
else
OBJS := $(OBJ_DIR)/kmod_info.o $(OBJ_DIR)/GarnetAccel.o
endif

.PHONY: all gates check-kext-kpi test clean check-mksdk

all: $(KEXT) check-kext-kpi gates

check-mksdk:
	@if [ -z "$(MKSDK)" ] || [ ! -d "$(MKSDK)/Headers" ]; then \
		echo "error: MKSDK must point to MacKernelSDK (missing Headers/)" >&2; \
		exit 1; \
	fi

$(GEN_DIR)/garnet_gate.inc: gates/gen_gate.py gates/common.py gates/leaves.py $(GARNET_LAYOUT_OUT)/model.json $(GARNET_LAYOUT_OUT)/forwarded.json
	@mkdir -p $(GEN_DIR)
	GARNET_LAYOUT_OUT="$(GARNET_LAYOUT_OUT)" $(PYTHON) gates/gen_gate.py $@

$(GEN_DIR)/garnet_tramp.inc: gates/gen_tramp.py gates/common.py gates/leaves.py $(GARNET_LAYOUT_OUT)/slots.json $(GARNET_LAYOUT_OUT)/forwarded.json
	@mkdir -p $(GEN_DIR)
	GARNET_LAYOUT_OUT="$(GARNET_LAYOUT_OUT)" $(PYTHON) gates/gen_tramp.py $@

$(OBJ_DIR)/kmod_info.o: src/kmod_info.c ../garnet/src/garnet_version.h | check-mksdk
	@mkdir -p $(OBJ_DIR)
	$(KEXT_CC) $(KEXT_CFLAGS) -c $< -o $@

$(OBJ_DIR)/GarnetAccel.o: src/GarnetAccel.cpp src/garnet_accel_display_impl.inc src/garnetaccel_pure.h src/GarnetMetalOps.h src/GarnetDisplayOps.h src/GarnetBootArgs.h $(GEN_DIR)/garnet_gate.inc $(GEN_DIR)/garnet_tramp.inc $(GARNET_LAYOUT_OUT)/IOAccelFamily2_decl.h | check-mksdk
	@mkdir -p $(OBJ_DIR)
	$(KEXT_CXX) $(KEXT_CXXFLAGS) -I$(GEN_DIR) -I$(GARNET_LAYOUT_OUT) -c $< -o $@

$(OBJ_DIR)/accel_latebind.o: src/accel_latebind.cpp src/accel_latebind_delegates_accel.inc src/accel_latebind_delegates_fb.inc src/accel_latebind.hpp src/accel_latebind_pure.h src/garnetaccel_pure.h src/GarnetMetalOps.h src/GarnetDisplayOps.h src/GarnetBootArgs.h src/GarnetPciIds.h src/GarnetUserspaceABI.h src/GarnetKextLock.h | check-mksdk
	@mkdir -p $(OBJ_DIR)
	$(KEXT_CXX) $(KEXT_CXXFLAGS) -c $< -o $@

$(PLIST): Info.plist
	@mkdir -p $(dir $@)
	@$(PYTHON) -c 'import re, sys; u, rel = sys.argv[1], int(sys.argv[2]); \
		assert re.fullmatch(r"[0-9a-f]{32}", u), f"GARNET_BUILD_UUID must be 32 lowercase hex chars: {u!r}"; \
		assert not (rel == 1 and u == "0" * 32), "RDNA4_RELEASE=1 forbids all-zero GARNET_BUILD_UUID"' \
		"$(GARNET_BUILD_UUID)" "$(RDNA4_RELEASE)"
ifeq ($(GARNET_BOOTKC_LATEBIND),1)
	$(PYTHON) -c 'import plistlib, sys; d = plistlib.load(open(sys.argv[1], "rb")); d["OSBundleRequired"] = "Root"; d["GarnetBootKCLateBind"] = True; d["GarnetBuildUUID"] = sys.argv[3]; d["IOKitPersonalities"] = {}; libs = d.get("OSBundleLibraries", {}); libs.pop("com.apple.iokit.IOAcceleratorFamily2", None); libs.pop("com.apple.iokit.IOGraphicsFamily", None); libs["com.apple.kpi.bsd"] = "20.0.0"; plistlib.dump(d, open(sys.argv[2], "wb"))' $< $@ "$(GARNET_BUILD_UUID)"
else
	$(PYTHON) -c 'import plistlib, sys; d = plistlib.load(open(sys.argv[1], "rb")); d["GarnetBuildUUID"] = sys.argv[3]; plistlib.dump(d, open(sys.argv[2], "wb"))' $< $@ "$(GARNET_BUILD_UUID)"
endif

$(BIN): $(OBJS)
	@mkdir -p $(dir $@)
ifeq ($(strip $(KEXT_LD)),)
	$(KEXT_CXX) -target x86_64-apple-macos11.0 -arch x86_64 -mmacosx-version-min=11.0 \
		-nostdlib -Xlinker -kext $(OBJS) $(KMOD_LIBS) -o $@
else
	$(KEXT_LD) -arch x86_64 -kext -macosx_version_min 11.0 $(OBJS) $(KMOD_LIBS) -o $@
endif
	@if $(GARNET_NM) -u $@ | grep -E 'Garnet|garnet|___chkstk_darwin|___cxa_pure_virtual|___udivti3|___divti3'; then \
		echo "FAIL: unexpected undefined Garnet or runtime symbol in $@" >&2; \
		exit 1; \
	fi
	@$(PYTHON) -c 'import subprocess, sys; \
		syms = {p[-1]: p[-2] for l in subprocess.run([sys.argv[1], sys.argv[2]], capture_output=True, text=True, check=True).stdout.splitlines() for p in (l.split(),) if len(p) >= 3}; \
		kbad = [(k, syms.get(k)) for k in ("_kmod_info", "__realmain", "__antimain") if syms.get(k, "") not in set("DdBbSs")] + [(k, syms.get(k)) for k in ("__start", "__stop") if syms.get(k, "") not in set("Tt")]; \
		(sys.stderr.write(f"FAIL: invalid kmod ABI symbol(s) in {sys.argv[2]}: {kbad}\n"), sys.exit(1)) if kbad else None' "$(GARNET_NM)" "$@"
ifeq ($(GARNET_BOOTKC_LATEBIND),1)
	@if $(GARNET_NM) -u $@ | grep -E 'IOGraphicsAccelerator2|IOAccel|IOFramebuffer'; then \
		echo "FAIL: static SysKC symbol leaked into GARNET_BOOTKC_LATEBIND=1 binary" >&2; \
		exit 1; \
	fi
endif

$(KEXT): $(BIN) $(PLIST)
ifeq ($(SIGN),1)
	codesign --force --sign - $(KEXT)
endif

$(HOST_GATE): gates/layout_gate_host.cpp src/garnetaccel_pure.h src/GarnetMetalOps.h src/GarnetDisplayOps.h
	@mkdir -p $(dir $@)
	$(HOST_CXX) -std=c++17 -O2 -Wall -Wextra -Werror -Isrc $< -o $@

check-kext-kpi: $(BIN)
	@$(PYTHON) ../../tools/ci/verify-kext-kpi.py --allow-local-text-relocs=0 --require-kmod-entry "$(BIN)"

gates: $(BIN) $(if $(filter 1,$(GARNET_BOOTKC_LATEBIND)),,$(HOST_GATE))
ifeq ($(GARNET_BOOTKC_LATEBIND),1)
	@echo "GARNET_BOOTKC_LATEBIND=1: zero static SysKC symbols verified"
else
	KEXT_CXX="$(KEXT_CXX)" GARNET_MKSDK="$(MKSDK)" GARNET_LAYOUT_OUT="$(GARNET_LAYOUT_OUT)" GARNET_NM="$(GARNET_NM)" \
		$(PYTHON) gates/gate_link.py $(BIN)
	GARNET_LAYOUT_OUT="$(GARNET_LAYOUT_OUT)" GARNET_NM="$(GARNET_NM)" \
		$(PYTHON) gates/layout_gate_host.py $(BIN) $(HOST_GATE)
endif

test:
	$(MAKE) -C tests all

clean:
	rm -rf $(BUILD)
