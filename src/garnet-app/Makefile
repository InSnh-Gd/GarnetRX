# Builds GarnetCoreTests, garnetctl, and Garnet.app using Apple Command Line Tools only (no Xcode.app required).
BUILD ?= build
SDK ?= $(shell xcrun --sdk macosx --show-sdk-path)
SWIFTC ?= swiftc
CXX ?= clang++
TARGET := x86_64-apple-macosx14.0
SWIFT_FLAGS := -target $(TARGET) -sdk $(SDK) -swift-version 5 -parse-as-library -O
GARNET_EMBED_PAYLOAD ?=
GARNET_EMBED_MEDIA_EXT ?=
SIGN_ID ?= -
SIGN_IDENTITY ?= $(SIGN_ID)
GARNET_SIGN_CA_DIR ?=
RCODESIGN ?= rcodesign
PYTHON3 ?= python3

CORE_SRCS := $(sort $(wildcard Sources/GarnetCore/*.swift))
CLI_SRCS := $(sort $(wildcard Sources/GarnetCLI/*.swift))
APP_SRCS := $(sort $(wildcard Sources/GarnetApp/*.swift))
TEST_SRCS := $(sort $(wildcard Tests/GarnetCoreTests/*.swift))

CTL_HELPER_SRCS := ../garnet-ctl/src/garnet_ctl_daemon.m ../garnet-ctl/src/garnet_ctl_pure.h ../garnet-ctl/include/GarnetControlABI.h
CTL_HELPER_PLIST := ../garnet-ctl/LaunchDaemons/org.garnet.ctl-helper.plist

PINNED_ANCHOR_GEN := $(BUILD)/generated/GarnetPinnedRootAnchorGenerated.swift
ifneq ($(strip $(GARNET_SIGN_CA_DIR)),)
PINNED_ANCHOR_FLAGS := -DGARNET_HAS_PINNED_ROOT_ANCHOR
PINNED_ANCHOR_SRCS := $(PINNED_ANCHOR_GEN)
PINNED_ANCHOR_DEPS := $(PINNED_ANCHOR_GEN)
else
PINNED_ANCHOR_FLAGS :=
PINNED_ANCHOR_SRCS :=
PINNED_ANCHOR_DEPS :=
endif

CLI_BIN := $(BUILD)/garnetctl
CTL_HELPER_BIN := $(BUILD)/garnet-ctl-helper
TEST_BIN := $(BUILD)/GarnetCoreTests
APP_BUNDLE := $(BUILD)/Garnet.app

.PHONY: all cli helper app test clean

all: cli app

$(BUILD):
	mkdir -p $(BUILD)

ifneq ($(strip $(GARNET_SIGN_CA_DIR)),)
$(PINNED_ANCHOR_GEN): $(GARNET_SIGN_CA_DIR)/root.cert.pem scripts/gen_pinned_anchor.py | $(BUILD)
	mkdir -p $(dir $@)
	$(PYTHON3) -B scripts/gen_pinned_anchor.py \
		--certificate "$(GARNET_SIGN_CA_DIR)/root.cert.pem" \
		--out "$@"
endif

cli: $(CLI_BIN)

$(CLI_BIN): $(CORE_SRCS) $(PINNED_ANCHOR_DEPS) $(CLI_SRCS) | $(BUILD)
	$(SWIFTC) $(SWIFT_FLAGS) $(PINNED_ANCHOR_FLAGS) $(CORE_SRCS) $(PINNED_ANCHOR_SRCS) $(CLI_SRCS) \
		-framework Foundation -framework CoreGraphics -framework CryptoKit -framework IOKit -framework Security \
		-o $@
	strip -x $@
	xattr -cr $@ 2>/dev/null || true
	if [ -n "$(GARNET_SIGN_CA_DIR)" ]; then \
		RCODESIGN="$(RCODESIGN)" bash ../../tools/rdna4/sign-with-anchor.sh --identifier org.garnet.cli "$(GARNET_SIGN_CA_DIR)" $@; \
		if codesign -dvv $@ 2>&1 | grep -q 'Signature=adhoc'; then \
			echo "garnetctl remained ad-hoc signed despite GARNET_SIGN_CA_DIR" >&2; \
			exit 1; \
		fi; \
	else \
		codesign --force --identifier org.garnet.cli --sign "$(SIGN_IDENTITY)" $@; \
	fi
	codesign --verify --strict $@

helper: $(CTL_HELPER_BIN)

$(CTL_HELPER_BIN): $(CTL_HELPER_SRCS) | $(BUILD)
	$(CXX) -x objective-c++ -std=c++17 -target $(TARGET) -isysroot $(SDK) -O2 -Wall -Wextra -Werror -fobjc-arc \
		-I../garnet-ctl/include -I../garnet-ctl/src -I../garnet/src \
		../garnet-ctl/src/garnet_ctl_daemon.m \
		-framework Foundation -framework IOKit -framework Security -o $@
	strip -x $@
	xattr -cr $@ 2>/dev/null || true
	if [ -n "$(GARNET_SIGN_CA_DIR)" ]; then \
		RCODESIGN="$(RCODESIGN)" bash ../../tools/rdna4/sign-with-anchor.sh --identifier org.garnet.ctl-helper "$(GARNET_SIGN_CA_DIR)" $@; \
		if codesign -dvv $@ 2>&1 | grep -q 'Signature=adhoc'; then \
			echo "garnet-ctl-helper remained ad-hoc signed despite GARNET_SIGN_CA_DIR" >&2; \
			exit 1; \
		fi; \
	else \
		codesign --force --identifier org.garnet.ctl-helper --sign "$(SIGN_IDENTITY)" $@; \
	fi
	codesign --verify --strict $@

$(TEST_BIN): $(CORE_SRCS) $(TEST_SRCS) | $(BUILD)
	$(SWIFTC) $(SWIFT_FLAGS) $(CORE_SRCS) $(TEST_SRCS) \
		-framework Foundation -framework CryptoKit -framework IOKit -framework Security \
		-o $@

test: $(TEST_BIN)
	$(if $(findstring /,$(TEST_BIN)),$(TEST_BIN),./$(TEST_BIN))

app: $(APP_BUNDLE)

$(APP_BUNDLE): $(CORE_SRCS) $(PINNED_ANCHOR_DEPS) $(APP_SRCS) $(CLI_BIN) $(CTL_HELPER_BIN) $(CTL_HELPER_PLIST) Resources/Info.plist Resources/AppIcon.icns | $(BUILD)
	rm -rf $(APP_BUNDLE)
	mkdir -p $(APP_BUNDLE)/Contents/MacOS $(APP_BUNDLE)/Contents/Resources $(APP_BUNDLE)/Contents/Library/LaunchDaemons
	cp Resources/Info.plist $(APP_BUNDLE)/Contents/Info.plist
	cp Resources/AppIcon.icns $(APP_BUNDLE)/Contents/Resources/AppIcon.icns
	$(SWIFTC) $(SWIFT_FLAGS) $(PINNED_ANCHOR_FLAGS) $(CORE_SRCS) $(PINNED_ANCHOR_SRCS) $(APP_SRCS) \
		-framework SwiftUI -framework AppKit -framework Foundation -framework CryptoKit -framework IOKit -framework Security \
		-o $(APP_BUNDLE)/Contents/MacOS/Garnet
	strip -x $(APP_BUNDLE)/Contents/MacOS/Garnet
	cp $(CLI_BIN) $(APP_BUNDLE)/Contents/Resources/garnetctl
	cp $(CTL_HELPER_BIN) $(APP_BUNDLE)/Contents/Library/LaunchDaemons/garnet-ctl-helper
	cp $(CTL_HELPER_PLIST) $(APP_BUNDLE)/Contents/Library/LaunchDaemons/org.garnet.ctl-helper.plist
	chmod 755 $(APP_BUNDLE)/Contents/MacOS/Garnet $(APP_BUNDLE)/Contents/Resources/garnetctl $(APP_BUNDLE)/Contents/Library/LaunchDaemons/garnet-ctl-helper
	chmod 644 $(APP_BUNDLE)/Contents/Library/LaunchDaemons/org.garnet.ctl-helper.plist
	if [ -n "$(GARNET_EMBED_PAYLOAD)" ]; then \
		[ -d "$(GARNET_EMBED_PAYLOAD)" ] || { echo "GARNET_EMBED_PAYLOAD not found: $(GARNET_EMBED_PAYLOAD)" >&2; exit 1; }; \
		mkdir -p $(APP_BUNDLE)/Contents/Resources/Payload; \
		cp -R "$(GARNET_EMBED_PAYLOAD)"/. $(APP_BUNDLE)/Contents/Resources/Payload/; \
	fi
	if [ -n "$(GARNET_EMBED_MEDIA_EXT)" ]; then \
		[ -d "$(GARNET_EMBED_MEDIA_EXT)" ] || { echo "GARNET_EMBED_MEDIA_EXT not found: $(GARNET_EMBED_MEDIA_EXT)" >&2; exit 1; }; \
		mkdir -p $(APP_BUNDLE)/Contents/PlugIns/GarnetVideoDecoder.appex; \
		cp -pR "$(GARNET_EMBED_MEDIA_EXT)"/. $(APP_BUNDLE)/Contents/PlugIns/GarnetVideoDecoder.appex/; \
	fi
	find $(APP_BUNDLE) \( -name '.DS_Store' -o -name '._*' \) -delete
	xattr -cr $(APP_BUNDLE) 2>/dev/null || true
	# Sign only the outer app bundle (never deep/recursive) so embedded Payload/ SHA256SUMS,
	# garnetctl, garnet-ctl-helper, and PlugIns/GarnetVideoDecoder.appex stay bit-identical.
	set -eu; \
	if [ -n "$(GARNET_SIGN_CA_DIR)" ]; then \
		for f in leaf.key.pem leaf.cert.pem intermediate.cert.pem root.cert.pem; do \
			[ -f "$(GARNET_SIGN_CA_DIR)/$$f" ] && [ ! -L "$(GARNET_SIGN_CA_DIR)/$$f" ] \
				|| { echo "Missing CA signing file: $(GARNET_SIGN_CA_DIR)/$$f" >&2; exit 1; }; \
		done; \
		command -v "$(RCODESIGN)" >/dev/null 2>&1 || { echo "Required tool not found: $(RCODESIGN)" >&2; exit 1; }; \
		if [ -d "$(APP_BUNDLE)/Contents/PlugIns/GarnetVideoDecoder.appex" ]; then \
			if ! codesign --verify --deep --strict "$(APP_BUNDLE)/Contents/PlugIns/GarnetVideoDecoder.appex" >/dev/null 2>&1 \
				|| codesign -dvv "$(APP_BUNDLE)/Contents/PlugIns/GarnetVideoDecoder.appex" 2>&1 | grep -q 'Signature=adhoc'; then \
				RCODESIGN="$(RCODESIGN)" bash ../../tools/rdna4/sign-with-anchor.sh \
					--entitlements ../garnet-media-ext/GarnetVideoDecoder.entitlements \
					"$(GARNET_SIGN_CA_DIR)" "$(APP_BUNDLE)/Contents/PlugIns/GarnetVideoDecoder.appex"; \
			fi; \
		fi; \
		tmp="$$(mktemp -d "$${TMPDIR:-/tmp}/garnet-app-sign.XXXXXXXX")"; \
		trap 'rm -rf "$$tmp"' EXIT; \
		"$(RCODESIGN)" sign --shallow -C /dev/null --timestamp-url none \
			--pem-file "$(GARNET_SIGN_CA_DIR)/leaf.key.pem" \
			--pem-file "$(GARNET_SIGN_CA_DIR)/leaf.cert.pem" \
			--pem-file "$(GARNET_SIGN_CA_DIR)/intermediate.cert.pem" \
			--pem-file "$(GARNET_SIGN_CA_DIR)/root.cert.pem" \
			"$(APP_BUNDLE)" "$$tmp/Garnet.app"; \
		[ -s "$$tmp/Garnet.app/Contents/_CodeSignature/CodeResources" ] \
			|| { echo "Missing bundle seal: $(APP_BUNDLE)" >&2; exit 1; }; \
		"$(RCODESIGN)" verify "$$tmp/Garnet.app/Contents/MacOS/Garnet" >/dev/null; \
		"$(RCODESIGN)" verify "$$tmp/Garnet.app/Contents/Resources/garnetctl" >/dev/null; \
		"$(RCODESIGN)" verify "$$tmp/Garnet.app/Contents/Library/LaunchDaemons/garnet-ctl-helper" >/dev/null; \
		if [ -d "$$tmp/Garnet.app/Contents/PlugIns/GarnetVideoDecoder.appex" ]; then \
			"$(RCODESIGN)" verify "$$tmp/Garnet.app/Contents/PlugIns/GarnetVideoDecoder.appex/Contents/MacOS/GarnetVideoDec" >/dev/null; \
			if [ -f "$$tmp/Garnet.app/Contents/PlugIns/GarnetVideoDecoder.appex/Contents/Resources/libvulkan_radeon.dylib" ]; then \
				"$(RCODESIGN)" verify "$$tmp/Garnet.app/Contents/PlugIns/GarnetVideoDecoder.appex/Contents/Resources/libvulkan_radeon.dylib" >/dev/null; \
			fi; \
		fi; \
		rm -rf "$(APP_BUNDLE)"; \
		mv "$$tmp/Garnet.app" "$(APP_BUNDLE)"; \
		if codesign -dvv "$(APP_BUNDLE)" 2>&1 | grep -q 'Signature=adhoc'; then \
			echo "Garnet.app remained ad-hoc signed despite GARNET_SIGN_CA_DIR" >&2; \
			exit 1; \
		fi; \
		if codesign -dvv "$(APP_BUNDLE)/Contents/Resources/garnetctl" 2>&1 | grep -q 'Signature=adhoc'; then \
			echo "Embedded garnetctl remained ad-hoc signed despite GARNET_SIGN_CA_DIR" >&2; \
			exit 1; \
		fi; \
		if codesign -dvv "$(APP_BUNDLE)/Contents/Library/LaunchDaemons/garnet-ctl-helper" 2>&1 | grep -q 'Signature=adhoc'; then \
			echo "Embedded garnet-ctl-helper remained ad-hoc signed despite GARNET_SIGN_CA_DIR" >&2; \
			exit 1; \
		fi; \
	else \
		codesign --force --sign "$(SIGN_IDENTITY)" "$(APP_BUNDLE)"; \
	fi
	codesign --verify --deep --strict "$(APP_BUNDLE)"
	set -eu; \
	if [ -d "$(APP_BUNDLE)/Contents/PlugIns/GarnetVideoDecoder.appex" ]; then \
		ent="$$(codesign -d --entitlements :- "$(APP_BUNDLE)/Contents/PlugIns/GarnetVideoDecoder.appex" 2>/dev/null)"; \
		printf '%s\n' "$$ent" | grep -q 'com.apple.security.app-sandbox' \
			|| { echo "Embedded GarnetVideoDecoder.appex missing app-sandbox entitlement" >&2; exit 1; }; \
		printf '%s\n' "$$ent" | grep -q 'com.apple.developer.mediaextension.videodecoder' \
			|| { echo "Embedded GarnetVideoDecoder.appex missing mediaextension.videodecoder entitlement" >&2; exit 1; }; \
		if [ -n "$(GARNET_SIGN_CA_DIR)" ] && codesign -dvv "$(APP_BUNDLE)/Contents/PlugIns/GarnetVideoDecoder.appex" 2>&1 | grep -q 'Signature=adhoc'; then \
			echo "Embedded GarnetVideoDecoder.appex remained ad-hoc signed despite GARNET_SIGN_CA_DIR" >&2; \
			exit 1; \
		fi; \
	fi

clean:
	rm -rf $(BUILD)
