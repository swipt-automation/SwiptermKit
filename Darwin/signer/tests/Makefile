ROOT := $(abspath ../../..)
OUT := $(ROOT)/build/macosx/signer-tests
CC := xcrun --sdk macosx clang -target arm64-apple-macos14.0
CFLAGS := -std=gnu2x -O2 -g -fno-common -fblocks -fno-autolink -Wall -Wextra -Werror -I../.. -I../../include \
	-DCERTIFICATES='"$(abspath ../certificates)"'
SOURCES := signer_test.c $(filter-out ../cache.c,$(wildcard ../*.c)) ../../shared/log.c ../../shared/universal.c \
	../../runner/loader/macho.c ../../runner/loader/segments.c ../../runner/loader/signature.c
HEADERS := $(wildcard ../*.h ../../shared/*.h ../../include/*.h ../../runner/loader/*.h) $(wildcard ../certificates/*)

.PHONY: test
test: $(OUT)/signer_test
	./fixtures.sh $(OUT)/fixtures
	$(OUT)/signer_test $(OUT)/fixtures

# AMFI rejects signatures with a team ID that are not anchored to Apple, as those of the test certificates are.
$(OUT)/cache.o: ../cache.c $(HEADERS) Makefile
	@mkdir -p $(@D)
	@$(CC) $(CFLAGS) -Ddarwin_macho_register=test_register -c $< -o $@

$(OUT)/signer_test: $(SOURCES) $(OUT)/cache.o $(HEADERS) Makefile
	@$(CC) $(CFLAGS) $(SOURCES) $(OUT)/cache.o -framework Security -framework CoreFoundation -o $@
