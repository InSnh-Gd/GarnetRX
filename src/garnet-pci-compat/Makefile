# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet contributors

.DEFAULT_GOAL := all

TARGET_NAME := GarnetPCIBarCompat
HOST_SYS    := $(shell uname -s)

BUILD    ?= build
MKSDK    ?= ../../build-toolchain/sdk
KEXT_LD  ?=
HOST_CXX ?= clang++
HOST_SAN ?= -fsanitize=address,undefined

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
TEST_BIN  := $(BUILD)/pci_bar_compat_test

CXX_OBJ := $(OBJ_DIR)/GarnetPCIBarCompat.o
C_OBJ   := $(OBJ_DIR)/kmod_info.o
OBJS    := $(CXX_OBJ) $(C_OBJ)
DEPS    := $(OBJS:.o=.d)

DARWIN_TRIPLE := -target x86_64-apple-macos11.0

KERNEL_DEFS := \
	-DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE \
	-DAPPLE -DNeXT -D_FORTIFY_SOURCE=0

KERNEL_COMMON_FLAGS := \
	$(DARWIN_TRIPLE) \
	-mkernel -nostdinc -fno-builtin -fno-common -fno-stack-protector \
	-Wall -Os -g -MMD -MP \
	$(KERNEL_DEFS) \
	-isystem $(MKSDK)/Headers -Isrc -I../garnet/src

KERNEL_CXX_FLAGS := \
	$(KERNEL_COMMON_FLAGS) \
	-std=c++17 -fapple-kext -fno-exceptions -fno-rtti \
	-fno-c++-static-destructors -fcheck-new

KERNEL_C_FLAGS := $(KERNEL_COMMON_FLAGS)

KMOD_LIBDIR := $(MKSDK)/Library/x86_64
KMOD_LIBS   := $(if $(wildcard $(KMOD_LIBDIR)/libkmodc++.a),-lkmodc++) -lkmod

LINK_FLAGS := \
	$(DARWIN_TRIPLE) \
	$(if $(KEXT_LD),--ld-path=$(KEXT_LD)) \
	-nostdlib -Xlinker -kext -Wl,-no_deduplicate \
	-L$(KMOD_LIBDIR)

FORBIDDEN_UNDEF_RE := Garnet|garnet::|garnet_pci|RDNA4|rdna4|pcibarcompat|Lilu|___chkstk_darwin|___cxa_pure_virtual|___udivti3|___divti3

.PHONY: all check-kext-kpi test clean

all: $(KEXT_DIR) check-kext-kpi

$(OBJ_DIR):
	@mkdir -p $@

$(CXX_OBJ): src/GarnetPCIBarCompat.cpp | $(OBJ_DIR)
	$(CXX) $(KERNEL_CXX_FLAGS) -c $< -o $@

$(C_OBJ): src/kmod_info.c ../garnet/src/garnet_version.h | $(OBJ_DIR)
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
	@python3 -c 'import subprocess, sys; \
		syms = {p[-1]: p[-2] for l in subprocess.run(sys.argv[1].split() + [sys.argv[2]], capture_output=True, text=True, check=True).stdout.splitlines() for p in (l.split(),) if len(p) >= 3}; \
		kbad = [(k, syms.get(k)) for k in ("_kmod_info", "__realmain", "__antimain") if syms.get(k, "") not in set("DdBbSs")] + [(k, syms.get(k)) for k in ("__start", "__stop") if syms.get(k, "") not in set("Tt")]; \
		(sys.stderr.write(f"error: invalid kmod ABI symbol(s) in {sys.argv[2]}: {kbad}\n"), sys.exit(1)) if kbad else None' "$(NM)" "$@" || { rm -f $@; exit 1; }

$(KEXT_PLST): Info.plist
	@mkdir -p $(dir $@)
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

test:
	@mkdir -p $(BUILD)
	$(HOST_CXX) -std=c++17 -O1 -g -Wall -Wextra -Werror $(HOST_SAN) \
		-Isrc tests/pci_bar_compat_test.cpp -o $(TEST_BIN)
	$(TEST_BIN)

clean:
	rm -rf $(BUILD)

-include $(DEPS)
