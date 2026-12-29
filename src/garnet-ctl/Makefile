# Builds libgarnetctl.dylib and garnet-ctl-helper on macOS, or runs host tests on Linux/macOS.
BUILD ?= build
CC ?= clang
CXX ?= clang++
TARGET ?= x86_64-apple-macosx14.0
INSTALL_NAME ?= /Library/Application Support/Garnet/lib/libgarnetctl.dylib

.PHONY: all lib daemon test clean

all: lib daemon

$(BUILD):
	mkdir -p $(BUILD)

lib: $(BUILD)/libgarnetctl.dylib

$(BUILD)/libgarnetctl.dylib: src/garnet_ctl.c include/GarnetControlABI.h | $(BUILD)
	$(CC) -target $(TARGET) -O2 -Wall -Wextra -Werror -dynamiclib \
		-install_name "$(INSTALL_NAME)" \
		-Iinclude -I../garnet/src \
		src/garnet_ctl.c -framework IOKit -framework CoreFoundation -o $@

daemon: $(BUILD)/garnet-ctl-helper

$(BUILD)/garnet-ctl-helper: src/garnet_ctl_daemon.m src/garnet_ctl_pure.h include/GarnetControlABI.h | $(BUILD)
	$(CXX) -x objective-c++ -std=c++17 -target $(TARGET) -O2 -Wall -Wextra -Werror -fobjc-arc \
		-Iinclude -Isrc -I../garnet/src \
		src/garnet_ctl_daemon.m -framework Foundation -framework IOKit -framework Security -o $@

test: $(BUILD)/garnet_ctl_pure_test
	$(BUILD)/garnet_ctl_pure_test

$(BUILD)/garnet_ctl_pure_test: tests/garnet_ctl_pure_test.cpp src/garnet_ctl_pure.h include/GarnetControlABI.h | $(BUILD)
	$(CXX) -std=c++17 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
		-Iinclude -Isrc -I../garnet/src \
		tests/garnet_ctl_pure_test.cpp -o $@

clean:
	rm -rf $(BUILD)
