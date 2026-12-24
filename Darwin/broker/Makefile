OUT := $(abspath ../../build/macosx/darwin-broker)
CC := xcrun --sdk macosx clang -target arm64-apple-macos14.0
CFLAGS := -std=gnu2x -O1 -g -fno-common -Wall -Wextra -Werror -fsanitize=undefined,address -I.. -I../include -MMD -MP
SOURCES := $(wildcard *.c tests/*.c)
OBJECTS := $(addprefix $(OUT)/,$(subst /,-,$(SOURCES:.c=.o)))
TEST := $(OUT)/broker_test

.PHONY: all test
all: $(TEST)

test: $(TEST)
	@$(TEST)

define compile
$(OUT)/$(subst /,-,$(1:.c=.o)): $(1) Makefile
	@mkdir -p $$(@D)
	@$$(CC) $$(CFLAGS) -c $$< -o $$@
endef
$(foreach source,$(SOURCES),$(eval $(call compile,$(source))))

$(TEST): $(OBJECTS)
	@$(CC) $(CFLAGS) $^ -o $@

-include $(OBJECTS:.o=.d)
