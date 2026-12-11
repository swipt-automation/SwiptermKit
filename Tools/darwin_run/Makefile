ROOT := ../..
BUILD := $(ROOT)/build/darwin_run$(SUFFIX)
CC := xcrun $(SDK) clang $(TARGET)
CFLAGS := -std=c23 -O2 -g -fno-common -Wall -Wextra -Werror -I$(ROOT)/VMM/include/CSwiptermKit -I$(ROOT)/Darwin/include -I$(ROOT)/VMM/deps/zstd/lib $(DEFINES) -MMD -MP
ZSTD_CFLAGS := -std=gnu11 -O2 -w -I$(ROOT)/VMM/deps/zstd/lib -I$(ROOT)/VMM/deps/zstd/lib/common -DZSTD_LEGACY_SUPPORT=0 -DXXH_NAMESPACE=swipterm_zstd_
DARWIN_SOURCES := $(wildcard $(ROOT)/Darwin/*.c)
DARWIN_OBJC_SOURCES := $(wildcard $(ROOT)/Darwin/*.m)
DARWIN_CXX_SOURCES := $(wildcard $(ROOT)/Darwin/*.cc)
DARWIN_SWIFT_SOURCES := $(wildcard $(ROOT)/Darwin/*.swift)
SWIFTC := xcrun $(SDK) swiftc $(TARGET)
FLAT_CFLAGS := -std=gnu2x -O2 -g -fno-common -Wall -Wextra -Werror -fvisibility=hidden -DCPU_FLAT=1 -I$(ROOT)/build -I$(ROOT)/VMM/include/CSwiptermKit -MMD -MP
FLAT_SOURCES := $(addprefix $(ROOT)/VMM/cpu/,cpu_exec.c cpu_fp_simd.c cpu_ldst.c cpu_pool.c cpu_sysreg.c cpu_flat.c)
ZSTD_SOURCES := $(wildcard $(ROOT)/VMM/deps/zstd/lib/common/*.c $(ROOT)/VMM/deps/zstd/lib/decompress/*.c)
OBJECTS := $(patsubst $(ROOT)/Darwin/%.c,$(BUILD)/darwin/%.o,$(DARWIN_SOURCES)) \
	$(patsubst $(ROOT)/Darwin/%.m,$(BUILD)/darwin/%.o,$(DARWIN_OBJC_SOURCES)) \
	$(patsubst $(ROOT)/Darwin/%.cc,$(BUILD)/darwin/%.o,$(DARWIN_CXX_SOURCES)) \
	$(patsubst $(ROOT)/Darwin/%.swift,$(BUILD)/darwin/%.swift.o,$(DARWIN_SWIFT_SOURCES)) \
	$(patsubst $(ROOT)/VMM/deps/zstd/lib/%.c,$(BUILD)/zstd/%.o,$(ZSTD_SOURCES)) \
	$(patsubst $(ROOT)/VMM/cpu/%.c,$(BUILD)/flat/%.o,$(FLAT_SOURCES)) $(BUILD)/flat/cpu_fast_arm64.o \
	$(BUILD)/darwin/darwin_arm64.o $(BUILD)/darwin-system.o $(BUILD)/darwin_run.o

$(BUILD)/darwin_run: $(OBJECTS)
	$(CC) -o $@ $^ -L$$(xcrun $(SDK) --show-sdk-path)/usr/lib/swift -framework Foundation -framework CoreGraphics \
		-framework ImageIO -lobjc -lc++

$(BUILD)/darwin/%.o: $(ROOT)/Darwin/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/darwin/%.o: $(ROOT)/Darwin/%.m
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -fobjc-arc -c $< -o $@

$(BUILD)/darwin/%.o: $(ROOT)/Darwin/%.cc
	@mkdir -p $(dir $@)
	$(CC) $(subst -std=c23,-std=c++23,$(CFLAGS)) -c $< -o $@

$(BUILD)/darwin/%.swift.o: $(ROOT)/Darwin/%.swift
	@mkdir -p $(dir $@)
	$(SWIFTC) -swift-version 5 -parse-as-library -O -g -module-name SwiptermDarwinRuntime -c $< -o $@

$(BUILD)/darwin/darwin_arm64.o: $(ROOT)/Darwin/darwin_arm64.S
	@mkdir -p $(dir $@)
	$(CC) -c $< -o $@

$(BUILD)/flat/%.o: $(ROOT)/VMM/cpu/%.c $(ROOT)/build/generated/.stamp
	@mkdir -p $(dir $@)
	$(CC) $(FLAT_CFLAGS) -c $< -o $@

$(BUILD)/flat/cpu_fast_arm64.o: $(ROOT)/VMM/cpu/cpu_fast_arm64.S $(ROOT)/build/generated/.stamp
	@mkdir -p $(dir $@)
	$(CC) $(FLAT_CFLAGS) -c $< -o $@

$(ROOT)/build/generated/.stamp: $(wildcard $(ROOT)/Tools/gen_a64/*.py)
	cd $(ROOT) && python3 Tools/gen_a64/generate.py

$(BUILD)/zstd/%.o: $(ROOT)/VMM/deps/zstd/lib/%.c
	@mkdir -p $(dir $@)
	$(CC) $(ZSTD_CFLAGS) -c $< -o $@

# build/darwin-system.S, which build_libswipterm writes, embeds the system image.
$(BUILD)/darwin-system.o: $(ROOT)/build/darwin-system.S $(ROOT)/build/darwin-system.tar.zst $(ROOT)/build/darwin-system.manifest
	@mkdir -p $(dir $@)
	cd $(ROOT) && $(CC) -c build/darwin-system.S -o $(abspath $@)

$(BUILD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

-include $(OBJECTS:.o=.d)
