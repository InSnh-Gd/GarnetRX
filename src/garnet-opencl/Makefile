# Builds libgarnetopencl (standalone OpenCL 3.0 ICD over RADV Vulkan 1.4).
# Supports macOS (.dylib + garnet.icd) and Linux (.so) offline host builds.
CC := clang
UNAME_S := $(shell uname -s)
TARGET ?= x86_64-apple-macos14.0
BUILD ?= $(or $(TMPDIR),/tmp)/garnet-opencl
VK_INCLUDE ?=
INSTALL_NAME ?= /usr/local/lib/libgarnetopencl.dylib
SIGN_ID ?= -
GARNET_SIGN_CA_DIR ?=
GARNET_OPT_BASELINE ?= 0

SRCS := \
	garnet_cl_icd.c \
	garnet_cl_vk.c \
	garnet_cl_compiler.c \
	garnet_cl_runtime.c \
	garnet_cl_mem.c \
	garnet_cl_program.c \
	garnet_cl_optional.c

HEADERS := \
	garnet_cl_types.h \
	garnet_cl_spv_pure.h \
	garnet_cl_probe_pure.h \
	garnet_cl_vk.h \
	garnet_cl_compiler.h \
	garnet_cl_internal.h

VK_INC_FLAG := $(if $(strip $(VK_INCLUDE)),-I"$(VK_INCLUDE)",)
COMMON_FLAGS := $(CPPFLAGS) $(VK_INC_FLAG) -I. $(CFLAGS) \
	-std=c11 -O2 -fPIC -Wall -Wextra -Werror -fvisibility=hidden

ifeq ($(UNAME_S),Darwin)
LIB_OUT := $(BUILD)/libgarnetopencl.dylib
ifeq ($(GARNET_OPT_BASELINE),1)
OPT_FLAGS :=
OPT_LINK :=
else
OPT_FLAGS := -march=x86-64-v3 -flto=thin -fno-math-errno -fno-trapping-math
OPT_LINK := -flto=thin -Wl,-cache_path_lto,$(BUILD)/.lto-cache
endif
TARGET_FLAGS := -target $(TARGET) $(OPT_FLAGS)
LINK_FLAGS := -dynamiclib -install_name "$(INSTALL_NAME)" $(OPT_LINK) -Wl,-dead_strip -framework CoreFoundation -framework IOKit -lpthread
else
LIB_OUT := $(BUILD)/libgarnetopencl.so
TARGET_FLAGS :=
LINK_FLAGS := -shared -ldl -lpthread
endif

.PHONY: all lib test clean

all: lib

lib: $(LIB_OUT)

$(BUILD):
	mkdir -p "$(BUILD)" "$(BUILD)/.lto-cache"

$(LIB_OUT): $(SRCS) $(HEADERS) garnet.icd Makefile | $(BUILD)
	$(CC) $(TARGET_FLAGS) $(COMMON_FLAGS) $(SRCS) $(LDFLAGS) $(LINK_FLAGS) -o "$@"
	cp garnet.icd "$(BUILD)/garnet.icd"
ifeq ($(UNAME_S),Darwin)
	xattr -cr "$@" 2>/dev/null || true
	if [ -n "$(GARNET_SIGN_CA_DIR)" ]; then \
		bash ../../tools/rdna4/sign-with-anchor.sh "$(GARNET_SIGN_CA_DIR)" "$@"; \
	else \
		codesign --force --sign "$(SIGN_ID)" "$@"; \
	fi
	codesign --verify --strict "$@"
	@printf '#include <dlfcn.h>\n#include <stdio.h>\nint main(int c,char **v){void *h=dlopen(v[1],RTLD_NOW|RTLD_LOCAL);if(!h){fprintf(stderr,"dlopen(RTLD_NOW) %%s: %%s\\n",v[1],dlerror());return 1;}dlclose(h);return 0;}\n' \
	  | $(CC) -target $(TARGET) -x c - -o "$(BUILD)/.dlopen-check" && \
	  "$(BUILD)/.dlopen-check" "$@" && rm -f "$(BUILD)/.dlopen-check"
else
	@printf '#include <dlfcn.h>\n#include <stdio.h>\nint main(int c,char **v){void *h=dlopen(v[1],RTLD_NOW|RTLD_LOCAL);if(!h){fprintf(stderr,"dlopen(RTLD_NOW) %%s: %%s\\n",v[1],dlerror());return 1;}dlclose(h);return 0;}\n' \
	  | $(CC) -x c - -ldl -o "$(BUILD)/.dlopen-check" && \
	  "$(BUILD)/.dlopen-check" "$@" && rm -f "$(BUILD)/.dlopen-check"
endif

test:
	$(MAKE) -C tests BUILD="$(BUILD)/tests" VK_INCLUDE="$(VK_INCLUDE)" test

clean:
	rm -rf "$(BUILD)"
