ROOT := $(abspath ..)
SDK ?= macosx
TARGET_macosx := arm64-apple-macos14.0
TARGET_iphoneos := arm64-apple-ios15.0
TARGET_iphonesimulator := arm64-apple-ios15.0-simulator
BUILD := $(ROOT)/build/$(SDK)
OUT := $(BUILD)/darwin
DIGEST := $(ROOT)/build/darwin-system.digest
CC := xcrun --sdk $(SDK) clang -target $(TARGET_$(SDK))
CFLAGS := -std=gnu2x -O2 -g -fno-common -fblocks -fno-autolink -Wall -Wextra -Werror -I. -Iinclude -Ishared -Irunner -Icontrol \
    -I../VMM/deps/zstd/lib -MMD -MP
SHARED := $(wildcard shared/*.c)
CONTROL := $(SHARED) $(wildcard control/*.c control/*.m)
RUNNER := $(SHARED) $(wildcard runner/*.c runner/*.m runner/*.S)
ZSTD := $(wildcard ../VMM/deps/zstd/lib/common/*.c ../VMM/deps/zstd/lib/decompress/*.c)
LIB_OBJECTS := $(addprefix $(OUT)/lib/,$(addsuffix .o,$(CONTROL))) $(patsubst ../VMM/deps/zstd/lib/%.c,$(OUT)/zstd/%.o,$(ZSTD))
RUN_OBJECTS := $(addprefix $(OUT)/exe/,$(addsuffix .o,$(RUNNER)))
LIB := $(BUILD)/libdarwin.a
BINARY := $(BUILD)/swipterm-darwin-runner

.PHONY: all cli
all: $(LIB)
ifneq ($(SDK),iphonesimulator)
all: $(BINARY)
endif
cli: all $(BUILD)/darwin_run

$(OUT)/lib/%.o: % Makefile $(DIGEST)
	@mkdir -p $(@D)
	@$(CC) $(CFLAGS) -DDARWIN_SYSTEM_DIGEST='"$(shell cat $(DIGEST))"' $(if $(filter %.m,$<),-fobjc-arc) -c $< -o $@

$(OUT)/exe/%.o: % Makefile
	@mkdir -p $(@D)
	@$(CC) $(CFLAGS) -DDARWIN_RUNNER=1 $(if $(filter %.m,$<),-fobjc-arc) -c $< -o $@

$(OUT)/zstd/%.o: ../VMM/deps/zstd/lib/%.c Makefile
	@mkdir -p $(@D)
	@$(CC) -std=gnu11 -O2 -w -I../VMM/deps/zstd/lib -I../VMM/deps/zstd/lib/common -DZSTD_LEGACY_SUPPORT=0 \
	    -DXXH_NAMESPACE=swipterm_zstd_ -MMD -MP -c $< -o $@

$(LIB): $(LIB_OBJECTS)
	@xcrun libtool -static -no_warning_for_no_symbols -o $@ $^

$(BINARY): $(RUN_OBJECTS) $(if $(filter iphoneos,$(SDK)),runner.entitlements)
	@$(CC) -o $@ $(RUN_OBJECTS) -lobjc -Wl,-stack_size,0x800000
ifeq ($(SDK),iphoneos)
	@codesign --force --sign - --timestamp=none --entitlements runner.entitlements $@
endif

$(BUILD)/darwin_run: ../Tools/darwin_run/darwin_run.c $(LIB) include/LibSwiptermDarwin.h
	@$(CC) -std=gnu2x -Wall -Wextra -Werror -O2 -Iinclude $< $(LIB) -framework CoreFoundation -framework Foundation -framework Security -lAppleArchive -o $@

-include $(LIB_OBJECTS:.o=.d) $(RUN_OBJECTS:.o=.d)

cli: $(addprefix $(BUILD)/darwin-system.,tar.zst manifest)

$(BUILD)/darwin-system.%: $(ROOT)/build/darwin-system.%
	@cp $< $@
