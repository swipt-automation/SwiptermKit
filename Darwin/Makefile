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
# Only the entries of the kernel layer are cancellation points.
KERNEL_CFLAGS = -D__DARWIN_NON_CANCELABLE=1 -DDARWIN_GATE_ENTRIES $(if $(filter shared/gate.S,$<),-I$(dir $@))
APFS := $(wildcard apfs/*.c)
APFS_PURE := apfs/apfs_unicode.c
HOT := $(APFS) control/fs_server.c control/fs_volume.c shared/fs_client.c runner/filesystem/vfd.c
SHARED := $(filter-out shared/fs_client.c,$(wildcard shared/*.c shared/*.S shared/utmpx/*.c))
CONTROL := $(SHARED) $(wildcard control/*.c) $(APFS)
RUNNER := $(SHARED) shared/fs_client.c $(APFS_PURE) $(wildcard runner/*.c runner/*/*.c runner/*/*.m runner/*/*.S)
# libtool names the members of a library after the files alone, and dsymutil skips members that share a name.
object = $(OUT)/$(subst /,-,$(1)).o
LIB_OBJECTS := $(foreach source,$(CONTROL),$(call object,$(source)))
LIB := $(BUILD)/libdarwin.a
BINARY := $(BUILD)/swipterm-darwin-runner

# The kernel layer, which shared/gate.h describes. The linker makes one object of it that has nothing but its entries, and
# it may use nothing but KERNEL_IMPORTS. Everything else calls the entries, by the names of the functions. What
# KERNEL_CHECK looks for are functions from above that would run inside.
KERNEL_COMMON := $(filter-out shared/directory.c shared/host_calls.c shared/plist.c shared/universal.c shared/utmpx/%,$(SHARED)) \
	shared/fs_client.c $(APFS_PURE) runner/kernel.c runner/shim.c \
	$(addprefix runner/filesystem/,attributes.c descriptor_calls.c descriptors.c directory.c image_volume.c io.c kqueue.c mmap.c mounts.c \
	nodes.c open.c paths.c private_calls.c quarantine.c resolve.c root.c statfs.c translate.c vfd.c xattr.c) \
	$(addprefix runner/process/,credentials.c file_actions.c instructions.c limits.c proc_info.c procinfo.c signal.c spawn.c \
	system_call.c task.c) \
	$(addprefix runner/sandbox/,profile.c regex.c sandbox.c) \
	$(addprefix runner/system/,nocancel.c ports.c socket.c sysctl.c terminal.c usb.c)
KERNEL := $(KERNEL_COMMON) runner/allocation.c runner/state.c runner/filesystem/fs_link.c runner/process/fork_state.c runner/process/memory.c \
	runner/process/wait.c runner/system/jit.c
KERNEL_IMPORTS := kernel.imports
KERNEL_CHECK := kernel.awk
KERNEL_OBJECT := $(OUT)/kernel.o
runner_object = $(OUT)/runner/$(subst /,-,$(1)).o
RUN_OBJECTS := $(foreach source,$(filter-out $(KERNEL),$(RUNNER)),$(call runner_object,$(source)))

# The runner once more, for processes that run several programs. What GUEST names keeps the state of such a program.
GUEST := $(addprefix runner/loader/,link.c images.c host.c search.c missing.c dyld_process.c dlfcn.c load.c macho.c \
	segments.c fixups.c classes.c sections.c signature.c) \
	$(addprefix runner/process/,credentials.c shell.c file_actions.c executable.c spawn.c responsibility.c system_call.c) \
	$(addprefix runner/filesystem/,directory.c root.c fts.c temporary.c copy.c xattr.c paths.c open.c statfs.c \
	quarantine.c descriptor_calls.c descriptors.c io.c translate.c vfd.c mmap.c private_calls.c host_paths.c libquarantine.c listing.c \
	security.c streams.c) $(wildcard runner/sandbox/*.c) \
	$(addprefix runner/system/,environment.c user_directories.c utmpx.c wtmpx.c) shared/program.c shared/utmpx/utmpx.c
ADAPTED := $(filter-out $(GUEST) shared/fs_client.c $(APFS_PURE) runner/main.c runner/allocation.c runner/state.c \
	runner/filesystem/fs_link.c runner/loader/loader.c runner/process/fork.c runner/process/fork_state.c runner/process/memory.c runner/process/wait.c runner/system/jit.c,$(RUNNER))
WORKER := $(GUEST) $(ADAPTED) shared/fs_client.c $(APFS_PURE) $(wildcard worker/*.c worker/*.m worker/*.S) \
	broker/client.c broker/message.c
WORKER_KERNEL := $(KERNEL_COMMON) $(addprefix worker/,arena.c code.c events.c fs_link.c heaps.c host_files.c jit.c memory.c payload.c process.c \
	records.c semaphore.c signals.c snapshot.c spawn.c terminal.c jit.S) broker/client.c broker/message.c
WORKER_KERNEL_OBJECT := $(OUT)/worker/kernel.o
worker_object = $(OUT)/worker/$(subst /,-,$(1)).o
WORKER_OBJECTS := $(foreach source,$(filter-out $(WORKER_KERNEL),$(WORKER)),$(call worker_object,$(source)))
# The module that a worker maps at a fixed address, and what its main executable links to do so.
MODULE := $(BUILD)/libdarwin_runner.dylib
BOOTSTRAP_LIB := $(BUILD)/libdarwin-worker.a
BOOTSTRAP := bootstrap/bootstrap.c broker/client.c broker/message.c shared/copy.c shared/copy.S shared/gate.c shared/gate.S shared/log.c control/allocation.c
BOOTSTRAP_OBJECTS := $(foreach source,$(BOOTSTRAP),$(call object,$(source)))

# What the host of such workers needs in addition to LIB.
HOST := $(wildcard extension/*.c signer/*.c) $(filter-out broker/client.c,$(wildcard broker/*.c))
HOST_OBJECTS := $(foreach source,$(HOST),$(call object,$(source)))
HOST_LIB := $(BUILD)/libdarwin-host.a

.PHONY: all workers
all: $(LIB) $(BINARY)

define compile
$(call object,$(1)): $(1) Makefile
	@mkdir -p $$(@D)
	@$$(CC) $$(CFLAGS) $$(if $$(filter $(1),$$(HOT)),-O3) $$(if $$(filter $(1),$$(KERNEL)),$$(KERNEL_CFLAGS)) -c $$< -o $$@
endef
$(foreach source,$(sort $(CONTROL) $(KERNEL) $(filter-out signer/certificate.c,$(HOST)) $(BOOTSTRAP)),\
	$(eval $(call compile,$(source))))

# Clang's CAS include tree omits #embed inputs.
$(call object,signer/certificate.c): signer/certificate.c Makefile
	@mkdir -p $(@D)
	@$(CC) $(BASE_CFLAGS) -MMD -MP -E -MT $@ -MF $(@:.o=.d) $< -o $(@:.o=.i)
	@$(CC) $(BASE_CFLAGS) $(CASFLAGS) -x c -c $(@:.o=.i) -o $@

define compile_runner
$(call runner_object,$(1)): $(1) $(OUT)/calls.h Makefile
	@mkdir -p $$(@D)
	@$$(CC) $$(CFLAGS) $$(if $$(filter %.S,$$<),,-include $(OUT)/calls.h) $$(if $$(filter %.m,$$<),-fobjc-arc) -c $$< -o $$@
endef
$(foreach source,$(filter-out $(KERNEL),$(RUNNER)),$(eval $(call compile_runner,$(source))))

define compile_worker
$(call worker_object,$(1)): $(1) $(if $(filter $(1),$(WORKER_KERNEL)),,$(OUT)/worker/calls.h) Makefile
	@mkdir -p $$(@D)
	@$$(CC) $$(CFLAGS) $$(if $$(filter $(1),$$(HOT)),-O3) $$(if $$(filter $(1),$$(WORKER_KERNEL)),$$(KERNEL_CFLAGS),$$(if $$(filter %.S,$(1)),,-include $(OUT)/worker/calls.h)) -DDARWIN_WORKER -fno-exceptions -fno-stack-protector $(2) $$(if $$(filter %.m,$$<),-fobjc-arc) -c $$< -o $$@
endef
$(foreach source,$(GUEST),$(eval $(call compile_worker,$(source),-include worker/guest.h)))
$(foreach source,$(ADAPTED),$(eval $(call compile_worker,$(source),$(if $(filter %.S,$(source)),,-include worker/names.h))))
$(foreach source,$(filter-out $(GUEST) $(ADAPTED),$(WORKER)),$(eval $(call compile_worker,$(source),)))

# The names of a kernel layer that need no entry.
UNGATED := sed -nE 's/^DARWIN_UNGATED\(([A-Za-z0-9_]+)\)$$/_\1/p'

define kernel
$(call $(3),shared/gate.S): $(1)/entries.inc
$(1)/entries.inc: $(foreach source,$(filter-out shared/gate.S,$(2)),$(call $(3),$(source))) $$(KERNEL_CHECK) Makefile
	@{ xcrun nm -gUj $$(filter %.o,$$^); xcrun otool -rv $$(filter %.o,$$^); \
		xcrun dwarfdump --debug-info $$(filter %.o,$$^); } | awk -f $$(KERNEL_CHECK) > $$@.tmp && mv $$@.tmp $$@

$(1)/kernel.o: $(foreach source,$(2),$(call $(3),$(source))) $$(KERNEL_IMPORTS) Makefile
	@$$(UNGATED) $(2) > $(1)/kernel.ungated
	@{ printf 'call_*\ncancel_*\n'; xcrun nm -gUj $$(filter %.o,$$^) | grep -xFf $(1)/kernel.ungated; } > $(1)/kernel.exports
	@$$(CC) -nostdlib -r -o $$@ $$(filter %.o,$$^) -Wl,-exported_symbols_list,$(1)/kernel.exports
	@imports=$$$$(xcrun nm -uj $$@ | grep -vxFf $$(KERNEL_IMPORTS)); [ -z "$$$$imports" ] || \
		{ echo "error: the kernel layer uses" $$$$imports; rm $$@; exit 1; }

# A header that is as it was does not count as changed.
$(1)/calls.stamp: $(1)/kernel.o
	@xcrun nm -gUj $$< | sed -n 's/^call_\(.*\)/#pragma redefine_extname \1 call_\1/p' > $$@
	@cmp -s $$@ $(1)/calls.h || cp $$@ $(1)/calls.h
$(1)/calls.h: $(1)/calls.stamp
	@:
endef
$(eval $(call kernel,$(OUT),$(KERNEL),object))
$(eval $(call kernel,$(OUT)/worker,$(WORKER_KERNEL),worker_object))

$(LIB): $(LIB_OBJECTS)
	@xcrun libtool -static -no_warning_for_no_symbols -o $@ $^

$(BINARY): $(RUN_OBJECTS) $(KERNEL_OBJECT) $(if $(filter iphoneos,$(SDK)),runner.entitlements)
	@$(CC) -o $@ $(RUN_OBJECTS) $(KERNEL_OBJECT) -lobjc -Wl,-stack_size,0x800000
ifeq ($(SDK),iphoneos)
	@codesign --force --sign - --timestamp=none --entitlements runner.entitlements $@
endif

# The address of the variables is ARENA_VARIABLES of worker/layout.h, relative to the module.
$(MODULE): $(WORKER_OBJECTS) $(WORKER_KERNEL_OBJECT)
	@$(CC) -dynamiclib -install_name @rpath/$(@F) -o $@ $^ -lobjc -Wl,-segaddr,__GUEST,0x1000000 \
		-Wl,-no_exported_symbols

$(BOOTSTRAP_LIB): $(BOOTSTRAP_OBJECTS)
	@xcrun libtool -static -o $@ $^

$(HOST_LIB): $(HOST_OBJECTS)
	@xcrun libtool -static -no_warning_for_no_symbols -o $@ $^

workers: $(LIB) $(HOST_LIB) $(BOOTSTRAP_LIB) $(MODULE)

-include $(LIB_OBJECTS:.o=.d) $(RUN_OBJECTS:.o=.d) $(foreach source,$(KERNEL),$(patsubst %.o,%.d,$(call object,$(source)))) \
	$(foreach source,$(WORKER),$(patsubst %.o,%.d,$(call worker_object,$(source)))) $(HOST_OBJECTS:.o=.d) $(BOOTSTRAP_OBJECTS:.o=.d)
