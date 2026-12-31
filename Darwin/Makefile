ROOT := $(abspath ..)
SDK ?= macosx
TARGET_macosx := arm64-apple-macos14.0
TARGET_iphoneos := arm64-apple-ios15.0
BUILD := $(ROOT)/build/$(SDK)
OUT := $(BUILD)/darwin
CC := xcrun --sdk $(SDK) clang -target $(TARGET_$(SDK))
BASE_CFLAGS := -std=gnu2x -O2 -g -fno-common -fblocks -fno-autolink -Wall -Wextra -Werror -I. -Iinclude
CASFLAGS := -fdepscan=inline "-fdepscan-prefix-map=$(ROOT)=/^src"
CFLAGS := $(BASE_CFLAGS) -MMD -MP $(CASFLAGS)
APFS := $(wildcard apfs/*.c)
APFS_PURE := apfs/apfs_unicode.c
HOT := $(APFS) control/fs_server.c control/fs_volume.c shared/fs_client.c runner/filesystem/vfd.c
SHARED := $(filter-out shared/fs_client.c,$(wildcard shared/*.c shared/utmpx/*.c))
CONTROL := $(SHARED) $(wildcard control/*.c) $(APFS)
RUNNER := $(SHARED) shared/fs_client.c $(APFS_PURE) $(wildcard runner/*.c runner/*/*.c runner/*/*.m runner/*/*.S)
# libtool names the members of a library after the files alone, and dsymutil skips members that share a name.
object = $(OUT)/$(subst /,-,$(1)).o
LIB_OBJECTS := $(foreach source,$(CONTROL),$(call object,$(source)))
RUN_OBJECTS := $(foreach source,$(RUNNER),$(call object,$(source)))
LIB := $(BUILD)/libdarwin.a
BINARY := $(BUILD)/swipterm-darwin-runner

# The runner once more, for processes that run several programs. What GUEST names keeps the state of such a program.
GUEST := $(addprefix runner/loader/,link.c images.c host.c search.c missing.c dyld_process.c dlfcn.c load.c macho.c \
	segments.c fixups.c classes.c sections.c signature.c) \
	$(addprefix runner/process/,credentials.c shell.c file_actions.c executable.c spawn.c responsibility.c system_call.c) \
	$(addprefix runner/filesystem/,directory.c root.c fts.c temporary.c copy.c xattr.c paths.c open.c statfs.c \
	quarantine.c descriptors.c translate.c vfd.c mmap.c private_calls.c) $(wildcard runner/sandbox/*.c) \
	$(addprefix runner/system/,environment.c user_directories.c utmpx.c wtmpx.c) shared/program.c shared/utmpx/utmpx.c
ADAPTED := $(filter-out $(GUEST) shared/fs_client.c $(APFS_PURE) runner/main.c runner/loader/loader.c \
	runner/process/fork.c runner/process/memory.c runner/process/wait.c runner/system/jit.c,$(RUNNER))
WORKER := $(GUEST) $(ADAPTED) shared/fs_client.c $(APFS_PURE) $(wildcard worker/*.c worker/*.m worker/*.S) \
	broker/client.c broker/message.c
worker_object = $(OUT)/worker/$(subst /,-,$(1)).o
WORKER_OBJECTS := $(foreach source,$(WORKER),$(call worker_object,$(source)))
# The module that a worker maps at a fixed address, and what its main executable links to do so.
MODULE := $(BUILD)/libdarwin_runner.dylib
BOOTSTRAP_LIB := $(BUILD)/libdarwin-worker.a
BOOTSTRAP := bootstrap/bootstrap.c broker/client.c broker/message.c shared/log.c
BOOTSTRAP_OBJECTS := $(foreach source,$(BOOTSTRAP),$(call object,$(source)))

# What the host of such workers needs in addition to LIB.
HOST := $(wildcard extension/*.c signer/*.c) $(filter-out broker/client.c,$(wildcard broker/*.c))
HOST_OBJECTS := $(foreach source,$(HOST),$(call object,$(source)))
HOST_LIB := $(BUILD)/libdarwin-host.a

.PHONY: all cli workers
all: $(LIB) $(BINARY)
cli: all workers $(BUILD)/darwin_run $(BUILD)/darwin_worker $(BUILD)/Frameworks/libdarwin_runner.dylib

define compile
$(call object,$(1)): $(1) Makefile
	@mkdir -p $$(@D)
	@$$(CC) $$(CFLAGS) $$(if $$(filter $(1),$$(HOT)),-O3) $$(if $$(filter %.m,$$<),-fobjc-arc) -c $$< -o $$@
endef
$(foreach source,$(sort $(CONTROL) $(RUNNER) $(filter-out signer/certificate.c,$(HOST)) $(BOOTSTRAP)),\
	$(eval $(call compile,$(source))))

# Clang's CAS include tree omits #embed inputs.
$(call object,signer/certificate.c): signer/certificate.c Makefile
	@mkdir -p $(@D)
	@$(CC) $(BASE_CFLAGS) -MMD -MP -E -MT $@ -MF $(@:.o=.d) $< -o $(@:.o=.i)
	@$(CC) $(BASE_CFLAGS) $(CASFLAGS) -x c -c $(@:.o=.i) -o $@

define compile_worker
$(call worker_object,$(1)): $(1) Makefile
	@mkdir -p $$(@D)
	@$$(CC) $$(CFLAGS) $$(if $$(filter $(1),$$(HOT)),-O3) -DDARWIN_WORKER -fno-exceptions -fno-stack-protector $(2) $$(if $$(filter %.m,$$<),-fobjc-arc) -c $$< -o $$@
endef
$(foreach source,$(GUEST),$(eval $(call compile_worker,$(source),-include worker/guest.h)))
$(foreach source,$(ADAPTED),$(eval $(call compile_worker,$(source),$(if $(filter %.S,$(source)),,-include worker/names.h))))
$(foreach source,$(filter-out $(GUEST) $(ADAPTED),$(WORKER)),$(eval $(call compile_worker,$(source),)))

$(LIB): $(LIB_OBJECTS)
	@xcrun libtool -static -no_warning_for_no_symbols -o $@ $^

$(BINARY): $(RUN_OBJECTS) $(if $(filter iphoneos,$(SDK)),runner.entitlements)
	@$(CC) -o $@ $(RUN_OBJECTS) -lobjc -Wl,-stack_size,0x800000
ifeq ($(SDK),iphoneos)
	@codesign --force --sign - --timestamp=none --entitlements runner.entitlements $@
endif

# The address of the variables is ARENA_VARIABLES of worker/layout.h, relative to the module.
$(MODULE): $(WORKER_OBJECTS)
	@$(CC) -dynamiclib -install_name @rpath/$(@F) -o $@ $^ -lobjc -Wl,-segaddr,__GUEST,0x1000000 \
		-Wl,-no_exported_symbols

$(BOOTSTRAP_LIB): $(BOOTSTRAP_OBJECTS)
	@xcrun libtool -static -o $@ $^

$(HOST_LIB): $(HOST_OBJECTS)
	@xcrun libtool -static -no_warning_for_no_symbols -o $@ $^

workers: $(LIB) $(HOST_LIB) $(BOOTSTRAP_LIB) $(MODULE)

$(BUILD)/darwin_run: ../Tools/darwin_run/darwin_run.c $(LIB) $(HOST_LIB) include/LibSwiptermDarwin.h \
	include/LibSwiptermDarwinExtension.h $(if $(filter iphoneos,$(SDK)),runner.entitlements)
	@$(CC) -std=gnu2x -Wall -Wextra -Werror -O2 -Iinclude $< $(HOST_LIB) $(LIB) -framework CoreFoundation \
		-framework Security -larchive -o $@
ifeq ($(SDK),iphoneos)
	@codesign --force --sign - --timestamp=none --entitlements runner.entitlements $@
endif

$(BUILD)/darwin_worker: ../Tools/darwin_run/darwin_worker.c $(BOOTSTRAP_LIB) include/darwin_worker.h \
	$(if $(filter iphoneos,$(SDK)),runner.entitlements)
	@$(CC) -std=gnu2x -Wall -Wextra -Werror -O2 -Iinclude $< $(BOOTSTRAP_LIB) -lobjc -o $@
ifeq ($(SDK),iphoneos)
	@codesign --force --sign - --timestamp=none --entitlements runner.entitlements $@
endif

$(BUILD)/Frameworks/libdarwin_runner.dylib: $(MODULE)
	@mkdir -p $(@D)
	@cp -f $< $@
ifeq ($(SDK),iphoneos)
	@codesign --force --sign - --timestamp=none $@
endif

-include $(LIB_OBJECTS:.o=.d) $(RUN_OBJECTS:.o=.d) $(WORKER_OBJECTS:.o=.d) $(HOST_OBJECTS:.o=.d) $(BOOTSTRAP_OBJECTS:.o=.d)
