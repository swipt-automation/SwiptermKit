ROOT := $(abspath ..)
SDK ?= macosx
TARGET_macosx := arm64-apple-macos14.0
TARGET_iphoneos := arm64-apple-ios15.0
TARGET_iphonesimulator := arm64-apple-ios15.0-simulator
BUILD := $(ROOT)/build/$(SDK)
OUT := $(BUILD)/darwin
CC := xcrun --sdk $(SDK) clang -target $(TARGET_$(SDK))
CFLAGS := -std=gnu2x -O2 -g -fno-common -fblocks -fno-autolink -Wall -Wextra -Werror -I. -Iinclude -MMD -MP
SHARED := $(wildcard shared/*.c shared/utmpx/*.c)
CONTROL := $(SHARED) $(wildcard control/*.c)
RUNNER := $(SHARED) $(wildcard runner/*.c runner/*/*.c runner/*/*.m runner/*/*.S)
# libtool names the members of a library after the files alone, and dsymutil skips members that share a name.
object = $(OUT)/$(subst /,-,$(1)).o
LIB_OBJECTS := $(foreach source,$(CONTROL),$(call object,$(source)))
RUN_OBJECTS := $(foreach source,$(RUNNER),$(call object,$(source)))
LIB := $(BUILD)/libdarwin.a
BINARY := $(BUILD)/swipterm-darwin-runner

.PHONY: all cli
all: $(LIB)
ifneq ($(SDK),iphonesimulator)
all: $(BINARY)
endif
cli: all $(BUILD)/darwin_run

define compile
$(call object,$(1)): $(1) Makefile
	@mkdir -p $$(@D)
	@$$(CC) $$(CFLAGS) $$(if $$(filter %.m,$$<),-fobjc-arc) -c $$< -o $$@
endef
$(foreach source,$(sort $(CONTROL) $(RUNNER)),$(eval $(call compile,$(source))))

$(LIB): $(LIB_OBJECTS)
	@xcrun libtool -static -no_warning_for_no_symbols -o $@ $^

$(BINARY): $(RUN_OBJECTS) $(if $(filter iphoneos,$(SDK)),runner.entitlements)
	@$(CC) -o $@ $(RUN_OBJECTS) -lobjc -Wl,-stack_size,0x800000
ifeq ($(SDK),iphoneos)
	@codesign --force --sign - --timestamp=none --entitlements runner.entitlements $@
endif

$(BUILD)/darwin_run: ../Tools/darwin_run/darwin_run.c $(LIB) include/LibSwiptermDarwin.h
	@$(CC) -std=gnu2x -Wall -Wextra -Werror -O2 -Iinclude $< $(LIB) -framework CoreFoundation -larchive -o $@

-include $(LIB_OBJECTS:.o=.d) $(RUN_OBJECTS:.o=.d)
