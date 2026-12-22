ROOT := $(abspath ..)
SDK ?= macosx
TARGET_macosx := arm64-apple-macos14.0
TARGET_iphoneos := arm64-apple-ios15.0
TARGET_iphonesimulator := arm64-apple-ios15.0-simulator
BUILD := $(ROOT)/build/$(SDK)
OUT := $(BUILD)/darwin
DIGEST := $(ROOT)/build/darwin-system.digest
CC := xcrun --sdk $(SDK) clang -target $(TARGET_$(SDK))
CFLAGS := -std=gnu2x -O2 -g -fno-common -fblocks -fno-autolink -Wall -Wextra -Werror -I. -Iinclude -MMD -MP
SHARED := $(wildcard shared/*.c shared/utmpx/*.c)
CONTROL := $(SHARED) $(wildcard control/*.c control/*/*.m)
RUNNER := $(SHARED) $(wildcard runner/*.c runner/*/*.c runner/*/*.m runner/*/*.S)
LIB_OBJECTS := $(addprefix $(OUT)/lib/,$(addsuffix .o,$(CONTROL)))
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
	@$(CC) $(CFLAGS) $(if $(filter %.m,$<),-fobjc-arc) -c $< -o $@

$(LIB): $(LIB_OBJECTS)
	@xcrun libtool -static -no_warning_for_no_symbols -o $@ $^

$(BINARY): $(RUN_OBJECTS) $(if $(filter iphoneos,$(SDK)),runner.entitlements)
	@$(CC) -o $@ $(RUN_OBJECTS) -lobjc -Wl,-stack_size,0x800000
ifeq ($(SDK),iphoneos)
	@codesign --force --sign - --timestamp=none --entitlements runner.entitlements $@
endif

$(BUILD)/darwin_run: ../Tools/darwin_run/darwin_run.c $(LIB) include/LibSwiptermDarwin.h
	@$(CC) -std=gnu2x -Wall -Wextra -Werror -O2 -Iinclude $< $(LIB) -framework CoreFoundation -framework Foundation -framework Security -lAppleArchive -larchive -o $@

-include $(LIB_OBJECTS:.o=.d) $(RUN_OBJECTS:.o=.d)
