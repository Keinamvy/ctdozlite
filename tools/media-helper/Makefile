CXX ?= g++
CXXFLAGS ?= -O2 -std=c++17 -Wall -Wextra -Wpedantic
INCLUDES := -Isrc
BUILD_DIR := build

UNAME_S := $(shell uname -s)

HELPER_BIN := $(BUILD_DIR)/ctdozlite-media-helper
TEST_BIN := $(BUILD_DIR)/test_core

COMMON_SRCS := src/main.cpp src/pixel_ops.cpp

ifeq ($(UNAME_S),Linux)
  PIPEWIRE_CFLAGS := $(shell pkg-config --exists libpipewire-0.3 && echo "-DHAVE_PIPEWIRE=1" && pkg-config --cflags libpipewire-0.3)
  PIPEWIRE_LIBS := $(shell pkg-config --exists libpipewire-0.3 && pkg-config --libs libpipewire-0.3)
  PLATFORM_SRCS := src/capture_linux.cpp src/codec_linux.cpp
  PLATFORM_CXXFLAGS := $(PIPEWIRE_CFLAGS) -Wno-pedantic
  PLATFORM_LDFLAGS := -lv4l2 -lv4lconvert -ldl -lpthread $(PIPEWIRE_LIBS)
else ifeq ($(UNAME_S),Darwin)
  CXX := clang++
  PLATFORM_SRCS := src/backend_macos.mm
  PLATFORM_CXXFLAGS := -ObjC++
  PLATFORM_LDFLAGS := -framework AVFoundation -framework CoreMedia -framework CoreVideo -framework VideoToolbox -framework Foundation -lpthread
else
  PLATFORM_SRCS := src/backend_windows.cpp
  PLATFORM_CXXFLAGS :=
  PLATFORM_LDFLAGS := -lmf -lmfplat -lmfreadwrite -lmfuuid -lole32
endif

.PHONY: all test clean

all: $(HELPER_BIN)

$(BUILD_DIR):
	@mkdir -p $(BUILD_DIR)

$(HELPER_BIN): $(COMMON_SRCS) $(PLATFORM_SRCS) | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $(PLATFORM_CXXFLAGS) $(COMMON_SRCS) $(PLATFORM_SRCS) -o $@ $(PLATFORM_LDFLAGS)

$(TEST_BIN): tests/test_core.cpp src/pixel_ops.cpp src/protocol.hpp src/pixel_ops.hpp src/backend.hpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) tests/test_core.cpp src/pixel_ops.cpp -o $@

test: $(TEST_BIN)
	./$(TEST_BIN)

clean:
	rm -rf $(BUILD_DIR)
