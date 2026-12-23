CC := clang
SHELL := $(shell command -v bash)
BUILD ?= build
VK_INCLUDE ?=
UNAME_S := $(shell uname -s)
SIGN_ID ?= -
GARNET_SIGN_CA_DIR ?=
GARNET_OPT_BASELINE ?= 0

VK_INC_FLAG := $(if $(strip $(VK_INCLUDE)),-I"$(VK_INCLUDE)",)
CFLAGS_COMMON := $(VK_INC_FLAG) -std=c11 -Wall -Wextra -Werror -O2 -fPIC -fvisibility=hidden
CFLAGS_TEST := $(VK_INC_FLAG) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all

ifeq ($(UNAME_S),Darwin)
LIB_EXT := dylib
ifeq ($(GARNET_OPT_BASELINE),1)
OPT_CFLAGS :=
OPT_LDFLAGS :=
else
OPT_CFLAGS := -march=x86-64-v3 -flto=thin
OPT_LDFLAGS := -flto=thin -Wl,-cache_path_lto,$(BUILD)/.lto-cache
endif
CFLAGS_COMMON += -arch x86_64 -mmacosx-version-min=14.0 $(OPT_CFLAGS)
LDFLAGS += -arch x86_64 -mmacosx-version-min=14.0
SHARED_FLAGS := -dynamiclib $(OPT_LDFLAGS) -install_name @rpath/libgarnet_afmf_layer.dylib
STAGE_LIB_PATH ?= /usr/local/lib/libgarnet_afmf_layer.dylib
LDLIBS := -lpthread
else
LIB_EXT := so
SHARED_FLAGS := -shared
STAGE_LIB_PATH ?= $(abspath $(BUILD))/libgarnet_afmf_layer.so
LDLIBS := -lpthread -ldl
endif

LAYER_LIB := $(BUILD)/libgarnet_afmf_layer.$(LIB_EXT)
LAYER_JSON := $(BUILD)/garnet_afmf_layer.json
SHADERS := afmf_downscale afmf_confidence_sad afmf_interpolate
SPV_OUTS := $(addprefix $(BUILD)/spv/,$(addsuffix .spv,$(SHADERS)))

.PHONY: all layer manifest shaders test clean

all: layer manifest

$(BUILD) $(BUILD)/spv:
	mkdir -p "$@" "$(BUILD)/.lto-cache"

layer: $(LAYER_LIB)

$(LAYER_LIB): garnet_afmf_layer.c garnet_afmf_layer.h garnet_afmf_policy_pure.h garnet_afmf_shaders.h ../garnet-fx/garnet_mlfg.h ../garnet-fx/garnet_fx_config_pure.h ../garnet-fx/garnet_plugin_host.h ../garnet-fx/garnet_plugin_host.c | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS_COMMON) $(SHARED_FLAGS) $< ../garnet-fx/garnet_plugin_host.c $(LDFLAGS) $(LDLIBS) -o $@
ifeq ($(UNAME_S),Darwin)
	xattr -cr "$@" 2>/dev/null || true
	if [ -n "$(GARNET_SIGN_CA_DIR)" ]; then \
		bash ../../tools/rdna4/sign-with-anchor.sh "$(GARNET_SIGN_CA_DIR)" "$@"; \
	else \
		codesign --force --sign "$(SIGN_ID)" "$@"; \
	fi
	codesign --verify --strict "$@"
endif

manifest: $(LAYER_JSON)

$(LAYER_JSON): garnet_afmf_layer.json.in | $(BUILD)
	sed 's|@GARNET_AFMF_LIBRARY_PATH@|$(STAGE_LIB_PATH)|g' "$<" > "$@"

$(BUILD)/spv/%.spv: shaders/%.comp | $(BUILD)/spv
	glslangValidator -V --target-env vulkan1.4 -o "$@" "$<"
	spirv-val --target-env vulkan1.4 "$@"

shaders: $(SPV_OUTS)

$(BUILD)/test-afmf-policy: tests/test_afmf_policy.c garnet_afmf_policy_pure.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS_TEST) -I. "$<" -lm -o "$@"

$(BUILD)/test-afmf-layer: tests/test_afmf_layer.c garnet_afmf_layer.c garnet_afmf_layer.h garnet_afmf_policy_pure.h garnet_afmf_shaders.h ../garnet-fx/garnet_fx_config_pure.h ../garnet-fx/garnet_plugin_host.h ../garnet-fx/garnet_plugin_host.c | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS_TEST) -I. "$<" garnet_afmf_layer.c ../garnet-fx/garnet_plugin_host.c $(LDLIBS) -lm -o "$@"

$(BUILD)/test-afmf-shaders: tests/test_afmf_shaders.c garnet_afmf_shaders.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS_TEST) -I. "$<" $(LDLIBS) -lm -o "$@"

test: $(BUILD)/test-afmf-policy $(BUILD)/test-afmf-layer $(BUILD)/test-afmf-shaders $(LAYER_LIB) $(LAYER_JSON) shaders
	"$(BUILD)/test-afmf-policy"
	"$(BUILD)/test-afmf-layer"
	"$(BUILD)/test-afmf-shaders" "$(BUILD)/spv"
	@set -euo pipefail; for s in $(SHADERS); do \
		spirv-val --target-env vulkan1.4 "$(BUILD)/spv/$${s}.embedded.spv"; \
		cmp -s "$(BUILD)/spv/$${s}.spv" "$(BUILD)/spv/$${s}.embedded.spv"; \
	done
	python3 -c 'import json,sys; d=json.load(open(sys.argv[1])); assert d["layer"]["name"]=="VK_LAYER_GARNET_afmf" and d["layer"]["disable_environment"]=={"GARNET_AFMF":"0"}' "$(LAYER_JSON)"

clean:
	rm -rf "$(BUILD)"
