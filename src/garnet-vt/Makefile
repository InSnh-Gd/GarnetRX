CC := clang
TARGET ?= x86_64-apple-macos12.0
BUILD ?= $(or $(TMPDIR),/tmp)/garnet-vt-$(TARGET)
VK_INCLUDE ?=
GARNET_OPT_BASELINE ?= 0

ifeq ($(GARNET_OPT_BASELINE),1)
OPT_CFLAGS :=
OPT_LDFLAGS :=
else
OPT_CFLAGS := -march=x86-64-v3 -flto=thin -fno-math-errno -fno-trapping-math
OPT_LDFLAGS := -flto=thin -Wl,-cache_path_lto,$(BUILD)/.lto-cache
endif

SOURCES := $(wildcard *.c)
HEADERS := $(wildcard *.h spi/*.h) ../garnet-metal/core/gm_gate_policy.h ../garnet-metal/garnet_video_device.h \
  ../garnet-metal/garnet_video_plan.h ../garnet/src/GarnetNativeABI.h ../garnet/src/amd/garnet_vcn_queue_pure.h

all: $(BUILD)/libgarnetvt.dylib

$(BUILD)/libgarnetvt.dylib: $(SOURCES) $(HEADERS) Makefile
	@test -n "$(VK_INCLUDE)" || { printf '%s\n' 'Set VK_INCLUDE to the locked Mesa include directory' >&2; exit 2; }
	mkdir -p "$(BUILD)" "$(BUILD)/.lto-cache"
	$(CC) -target $(TARGET) $(CPPFLAGS) -I../garnet-metal -I../garnet/src -I"$(VK_INCLUDE)" $(CFLAGS) \
	  -std=c11 -O2 $(OPT_CFLAGS) -Wall -Wextra -Werror -fvisibility=hidden -dynamiclib $(OPT_LDFLAGS) $(LDFLAGS) \
	  -framework CoreFoundation -framework CoreMedia -framework CoreVideo -framework IOKit -framework IOSurface -framework VideoToolbox \
	  -install_name @rpath/libgarnetvt.dylib $(SOURCES) -o "$@"
	@if [ "$$(uname -s)" = Darwin ]; then \
	  printf '#include <dlfcn.h>\n#include <stdio.h>\nint main(int c,char **v){void *h=dlopen(v[1],RTLD_NOW|RTLD_LOCAL);if(!h){fprintf(stderr,"dlopen(RTLD_NOW) %%s: %%s\\n",v[1],dlerror());return 1;}dlclose(h);return 0;}\n' \
	    | $(CC) -target $(TARGET) -x c - -o "$(BUILD)/.dlopen-check" && \
	  "$(BUILD)/.dlopen-check" "$@" && rm -f "$(BUILD)/.dlopen-check"; \
	fi

.PHONY: all
