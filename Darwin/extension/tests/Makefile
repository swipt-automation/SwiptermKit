ROOT := $(abspath ../../..)
LIBRARIES := $(ROOT)/build/macosx
OUT := $(LIBRARIES)/extension-tests
CC := xcrun --sdk macosx clang -target arm64-apple-macos14.0
CFLAGS := -std=gnu2x -O1 -g -fno-common -Wall -Wextra -Werror -I../.. -I../../include
HOST := host.c $(LIBRARIES)/libdarwin-host.a $(LIBRARIES)/libdarwin.a -framework CoreFoundation -framework Security \
	-larchive
MODULE := $(OUT)/Frameworks/libdarwin_runner.dylib

PARTS := guest host signed

.PHONY: all test libraries $(PARTS:%=test-%)
all: $(OUT)/worker $(OUT)/run $(OUT)/test $(OUT)/guest $(OUT)/library.dylib $(MODULE)

# SYSTEM names the directory of the macOS system.
test: $(PARTS:%=test-%)

$(PARTS:%=test-%): test-%: all
	@$(OUT)/test $* $(OUT)/worker $(or $(SYSTEM),$(error SYSTEM is not set)) $(OUT)/guest $(OUT)/library.dylib

libraries:
	@$(MAKE) -C ../.. SDK=macosx workers

$(OUT)/worker: worker.c libraries
	@mkdir -p $(@D)
	@$(CC) $(CFLAGS) $< $(LIBRARIES)/libdarwin-worker.a -lobjc -o $@

$(MODULE): libraries
	@mkdir -p $(@D)
	@cp -c $(LIBRARIES)/$(@F) $@

$(OUT)/run $(OUT)/test: $(OUT)/%: %.c host.c host.h libraries
	@mkdir -p $(@D)
	@$(CC) $(CFLAGS) $< $(HOST) -o $@

$(OUT)/guest: guest.c Makefile
	@mkdir -p $(@D)
	@$(CC) $(CFLAGS) $< -o $@

$(OUT)/library.dylib: library.c Makefile
	@mkdir -p $(@D)
	@$(CC) $(CFLAGS) -dynamiclib $< -o $@
