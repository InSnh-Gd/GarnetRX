# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet contributors

.DEFAULT_GOAL := all

TARGET_NAME := SMCGarnetGPU
HOST_SYS    := $(shell uname -s)

BUILD    ?= build
MKSDK    ?= ../../build-toolchain/sdk
KEXT_LD  ?=

ifeq ($(filter $(origin CXX),command line),)
ifeq ($(filter g++,$(notdir $(CXX))),g++)
CXX := clang++
endif
endif
ifeq ($(filter $(origin CC),command line),)
ifeq ($(filter gcc cc,$(notdir $(CC))),$(notdir $(CC)))
CC := clang
endif
endif
ifeq ($(origin CXX),default)
CXX := clang++
endif
ifeq ($(origin CC),default)
CC := clang
endif
CXX ?= clang++
CC  ?= clang

ifeq ($(HOST_SYS),Darwin)
NM      := nm -arch x86_64
CXXFILT := c++filt
SIGN    ?= 1
else
NM      := llvm-nm
CXXFILT := $(shell command -v llvm-cxxfilt || command -v c++filt || echo llvm-cxxfilt) -_
SIGN    ?= 0
endif

ifeq ($(filter $(SIGN),0 1),)
$(error SIGN must be 0 or 1, got: $(SIGN))
endif

KEXT_DIR  := $(BUILD)/$(TARGET_NAME).kext
KEXT_EXEC := $(KEXT_DIR)/Contents/MacOS/$(TARGET_NAME)
KEXT_PLST := $(KEXT_DIR)/Contents/Info.plist
OBJ_DIR   := $(BUILD)/obj

CXX_SRCS := src/smc_garnet_gpu.cpp src/smc_fan_bridge.cpp
C_SRCS   := src/kmod_info.c
CXX_OBJS := $(patsubst src/%.cpp,$(OBJ_DIR)/%.o,$(CXX_SRCS))
C_OBJS   := $(patsubst src/%.c,$(OBJ_DIR)/%.o,$(C_SRCS))
OBJS     := $(CXX_OBJS) $(C_OBJS)
DEPS     := $(OBJS:.o=.d)

DARWIN_TRIPLE := -target x86_64-apple-macos11.0

KERNEL_DEFS := \
	-DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE \
	-DAPPLE -DNeXT -D_FORTIFY_SOURCE=0 \
	-DPRODUCT_NAME=SMCGarnetGPU -DMODULE_VERSION=0.2.7 \
	-DLILU_CUSTOM_KMOD_INIT=1 -DLILU_CUSTOM_IOKIT_INIT=1 -DLILU_USE_KEXT_VERSION=1

KERNEL_COMMON_FLAGS := \
	$(DARWIN_TRIPLE) \
	-mkernel -nostdinc -fno-builtin -fno-common -fno-stack-protector \
	-Wall -Os -g -MMD -MP \
	$(KERNEL_DEFS) \
	-isystem $(MKSDK)/Headers \
	-Isrc -I../garnet/src -isystem vendor -isystem vendor/Lilu

KERNEL_CXX_FLAGS := \
	$(KERNEL_COMMON_FLAGS) \
	-std=c++17 -fapple-kext -fno-exceptions -fno-rtti \
	-fno-c++-static-destructors -fno-sized-deallocation -fcheck-new

KERNEL_C_FLAGS := $(KERNEL_COMMON_FLAGS)

KMOD_LIBDIR := $(firstword $(foreach d,$(MKSDK)/Library/universal $(MKSDK)/Library/x86_64 $(MKSDK)/Library/Frameworks/Kernel.framework/Versions/A/Libraries,$(if $(wildcard $(d)/libkmod.a),$(d),)))
KMOD_LIBS   := $(if $(wildcard $(KMOD_LIBDIR)/libkmodc++.a),-lkmodc++) -lkmod

LINK_FLAGS := \
	$(DARWIN_TRIPLE) \
	$(if $(KEXT_LD),--ld-path=$(KEXT_LD)) \
	-nostdlib -Xlinker -kext -Wl,-no_deduplicate \
	-L$(KMOD_LIBDIR)

# Undefined symbols from Lilu and VirtualSMC are resolved by the kernel linker
# via OSBundleLibraries; symbols from Garnet.kext or compiler runtime helpers
# must never appear. Anchor sized operator delete so OSObject::operator delete
# (standard XNU IOKit base class method) is not falsely rejected.
FORBIDDEN_UNDEF_RE := GarnetDriver|GarnetHDAU|garnet_fan_|RDNA4|rdna4|(^|[[:space:]])operator delete\(void\*, unsigned long\)|___chkstk_darwin|___cxa_pure_virtual|___udivti3|___divti3

.PHONY: all check-vendor check-kext-kpi test clean

all: check-vendor $(KEXT_DIR) check-kext-kpi

check-vendor:
	@python3 -c 'import hashlib, pathlib, sys; \
		root = pathlib.Path("vendor"); \
		parts = (root / "UPSTREAM.lock").read_text(encoding="utf-8").split("\n[files]\n", 1); \
		expected = dict(l.strip().split(None, 1)[::-1] for l in (parts[1].splitlines() if len(parts) == 2 else []) if l.strip() and not l.strip().startswith("#")); \
		actual = {p.relative_to(root).as_posix() for p in root.rglob("*") if p.is_file() and p.name != "UPSTREAM.lock"}; \
		missing = sorted(set(expected) - actual); extra = sorted(actual - set(expected)); \
		mismatched = [rel for rel, h in sorted(expected.items()) if rel in actual and hashlib.sha256((root / rel).read_bytes()).hexdigest() != h]; \
		errs = ([f"missing: {missing}"] if missing else []) + ([f"extra: {extra}"] if extra else []) + ([f"sha256 mismatch: {mismatched}"] if mismatched else []); \
		(sys.stderr.write("error: vendor/UPSTREAM.lock verification failed: " + "; ".join(errs) + "\n"), sys.exit(1)) if (errs or not expected) else print(f"PASS: vendor/UPSTREAM.lock verified ({len(expected)} files)")'

$(OBJ_DIR):
	@mkdir -p $@

$(OBJ_DIR)/%.o: src/%.cpp | $(OBJ_DIR)
	$(CXX) $(KERNEL_CXX_FLAGS) -c $< -o $@

$(OBJ_DIR)/kmod_info.o: ../garnet/src/garnet_version.h

$(OBJ_DIR)/%.o: src/%.c | $(OBJ_DIR)
	$(CC) $(KERNEL_C_FLAGS) -c $< -o $@

$(KEXT_EXEC): $(OBJS)
	@mkdir -p $(dir $@)
	$(CXX) $(LINK_FLAGS) $(OBJS) $(KMOD_LIBS) -o $@
	@bad="$$($(NM) -u $@ | $(CXXFILT) | grep -E '$(FORBIDDEN_UNDEF_RE)' || true)"; \
	if [ -n "$$bad" ]; then \
		echo "error: forbidden undefined symbols in $@:" >&2; \
		printf '%s\n' "$$bad" >&2; \
		rm -f $@; \
		exit 1; \
	fi
	@undef="$$($(NM) -u $@ | $(CXXFILT))"; \
	if printf '%s\n' "$$undef" | grep -q 'LiluAPI::requestAccess(' && \
	   ! printf '%s\n' "$$undef" | grep -q 'LiluAPI::releaseAccess('; then \
		echo "error: $@ references LiluAPI::requestAccess without LiluAPI::releaseAccess (early-boot Lilu lock deadlock)" >&2; \
		rm -f $@; \
		exit 1; \
	fi
	@python3 -c 'import subprocess, sys; \
		syms = {p[-1]: p[-2] for l in subprocess.run(sys.argv[1].split() + [sys.argv[2]], capture_output=True, text=True, check=True).stdout.splitlines() for p in (l.split(),) if len(p) >= 3}; \
		kbad = [(k, syms.get(k)) for k in ("_kmod_info", "__realmain", "__antimain") if syms.get(k, "") not in set("DdBbSs")] + [(k, syms.get(k)) for k in ("__start", "__stop") if syms.get(k, "") not in set("Tt")]; \
		(sys.stderr.write(f"error: invalid kmod ABI symbol(s) in {sys.argv[2]}: {kbad}\n"), sys.exit(1)) if kbad else None' "$(NM)" "$@" || { rm -f $@; exit 1; }

$(KEXT_PLST): Info.plist
	@mkdir -p $(dir $@)
	@python3 -c 'import plistlib, re, sys; \
		p = plistlib.load(open(sys.argv[1], "rb")); \
		st = {"d": 0, "a": 1, "b": 2, None: 3}; \
		v = lambda s: (lambda m: (int(m[1]), int(m[2]), int(m[3]), st[m[4]], int(m[5] or 0)) if m else (_ for _ in ()).throw(AssertionError(f"invalid kext version: {s}")))(re.fullmatch(r"(\d+)\.(\d+)\.(\d+)(?:([dab])(\d+))?", str(s))); \
		cv, bv = p.get("OSBundleCompatibleVersion"), p.get("CFBundleVersion"); \
		(sys.stderr.write(f"error: OSBundleCompatibleVersion ({cv}) > CFBundleVersion ({bv})\n"), sys.exit(1)) if (cv and bv and v(cv) > v(bv)) else None' $<
	cp $< $@

$(KEXT_DIR): $(KEXT_EXEC) $(KEXT_PLST)
	@find $@ \( -name '.DS_Store' -o -name '._*' \) -delete
ifeq ($(SIGN),1)
	xattr -cr $@
	codesign --force --sign - $@
	@test -f $@/Contents/_CodeSignature/CodeResources
endif

check-kext-kpi: $(KEXT_EXEC)
	@python3 ../../tools/ci/verify-kext-kpi.py --allow-local-text-relocs=0 --require-kmod-entry "$(KEXT_EXEC)"

test: check-vendor
	$(MAKE) -C tests BUILD=$(abspath $(BUILD))/tests test

clean:
	rm -rf $(BUILD)

-include $(DEPS)
