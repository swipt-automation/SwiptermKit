#ifndef DARWIN_INTERNAL_H
#define DARWIN_INTERNAL_H

#include "../VMM/include/CSwiptermKit/swipterm.h"
#include "include/LibSwiptermDarwin.h"

#include <limits.h>
#include <mach-o/loader.h>
#include <mach/mach_types.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <spawn.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>

enum : size_t {
    DARWIN_PAGE_SIZE = 16384,
    DARWIN_EXEC_REGION_SIZE = 1ULL << 30,
    // Size of the guest code region a debugger prepares where this process cannot make executable memory itself.
    DARWIN_PREPARED_EXEC_SIZE = 512ULL << 20,
    DARWIN_CHUNK_SIZE = 64ULL << 20,
    DARWIN_STATE_SIZE = 256 * 1024,
    DARWIN_MAIN_STACK_SIZE = 8ULL << 20,
    DARWIN_THREAD_STACK_SIZE = 512ULL << 10,
    DARWIN_HOST_STACK_SIZE = 1ULL << 20,
    DARWIN_SIGNAL_STACK_SIZE = 64ULL << 10,
    DARWIN_PATH_MAX = 1024,
};

enum : int {
    DARWIN_MAX_FDS = 1024,
    // Host signal the runtime sends to its own threads to stop, interrupt or resume guest code.
    DARWIN_SIGNAL_RUNTIME = SIGEMT,
};

#define DARWIN_PAGE_ROUND(x) (((x) + DARWIN_PAGE_SIZE - 1) & ~(uintptr_t)(DARWIN_PAGE_SIZE - 1))

typedef struct darwin_container darwin_container;
typedef struct darwin_domain darwin_domain;
typedef struct darwin_process darwin_process;
typedef struct darwin_thread darwin_thread;
typedef struct darwin_image darwin_image;
typedef struct darwin_host_library darwin_host_library;
typedef struct darwin_file darwin_file;
typedef struct darwin_libc darwin_libc;
typedef struct darwin_semaphore darwin_semaphore;
typedef struct darwin_port darwin_port;
typedef struct darwin_sandbox darwin_sandbox;

// MARK: - libSystem exports

typedef enum : uint32_t {
    // The export enters the runtime: the call switches to the host thread state (TSD, errno) and may block, be
    // interrupted by signals and end the thread.
    DARWIN_SHIM_KERNEL = 0,
    // The export runs directly on the guest thread state. It neither blocks nor touches host thread state (errno,
    // malloc, locks, dispatch, Objective-C, logging), as memcpy or an atomic operation does not.
    DARWIN_SHIM_DIRECT = 1U << 0,
} darwin_shim_flags;

typedef struct {
    const char *name;
    const void *address;
    darwin_shim_flags flags;
} darwin_shim;

// Exports `function` to guests as the libSystem symbol `symbol`.
#define DARWIN_SHIM_AS(symbol, function)                                                                               \
    __attribute__((used, section("__DATA_CONST,__darwin_shims"))) static const darwin_shim darwin_shim_##symbol = {    \
        #symbol, (const void *)function, DARWIN_SHIM_KERNEL};

// Exports `function` to guests as the libSystem symbol `symbol`, called with DARWIN_SHIM_DIRECT.
#define DARWIN_SHIM_DIRECT_AS(symbol, function)                                                                        \
    __attribute__((used, section("__DATA_CONST,__darwin_shims"))) static const darwin_shim darwin_shim_##symbol = {    \
        #symbol, (const void *)function, DARWIN_SHIM_DIRECT};

// Exports `shim_<symbol>` to guests as the libSystem symbol `symbol`.
#define DARWIN_SHIM(symbol) DARWIN_SHIM_AS(symbol, shim_##symbol)

// MARK: - Executable memory

// Page-aligned bytes of an image, from `offset` bytes after its base.
typedef struct {
    size_t offset;
    size_t size;
} darwin_range;

// Sets up memory for guest code, deciding with the first call whether it runs natively or in the interpreter. Returns 0,
// EINVAL when `mode` contradicts that decision, or ENOMEM.
int darwin_exec_init(swipterm_darwin_execution_mode mode, char **error_message);
// Reserves a contiguous range for an image of `size` bytes whose `code` ranges hold executable segments.
uintptr_t darwin_exec_reserve(size_t size, const darwin_range *code, uint32_t code_count);
// Publishes `size` bytes at `address` (inside a reservation) as executable code taken from `staging`.
bool darwin_exec_commit_code(uintptr_t address, const void *staging, size_t size, char **error_message);
// Releases a reservation made by darwin_exec_reserve, including the data pages placed into it and, once `committed`,
// its code.
void darwin_exec_release(uintptr_t address, size_t size, const darwin_range *code, uint32_t code_count,
                         bool committed);
// Moves the data pages of an image from `staging` to `address` inside its reservation.
bool darwin_exec_place_data(uintptr_t address, void *staging, size_t size, char **error_message);
size_t darwin_exec_code_bytes(void);
// Whether reserving `size` more bytes leaves half the memory for guest images free.
bool darwin_exec_has_spare(size_t size);
// Whether `address` lies in memory that holds guest code. Safe in signal handlers.
bool darwin_exec_contains(uintptr_t address);
// Whether `address` lies on a page of guest code, including memory guests mapped executable for the interpreter. Safe in
// signal handlers.
bool darwin_exec_code(uintptr_t address);
// Registers or unregisters memory that guests mapped executable, which the interpreter runs code from.
void darwin_exec_register(uintptr_t address, size_t size, bool executable);

// MARK: - Interpreter

// Guest code runs in the interpreter rather than natively. Decided once by darwin_exec_init.
extern bool darwin_interpreting;

// Frame records of native calls made by interpreted guest code, kept per thread in domain memory so that forks resume
// the calls they inherit.
typedef struct {
    uintptr_t *base;
    uintptr_t *top;
    uintptr_t *limit;
} darwin_shadow;

// An address host code calls in place of the guest function at `function`: `function` itself when it is host code
// or guest code runs natively. Host code that calls guest function pointers goes through this.
void *darwin_guest_function(const void *function);
// The guest function that `address`, a thunk darwin_guest_function returned, stands for, or `address` itself.
uintptr_t darwin_guest_address(uintptr_t address);
// Drops the thunks of guest code in [address, address + size) and what the interpreter decoded there.
void darwin_interp_release(uintptr_t address, size_t size);
// Drops what the interpreter decoded from [address, address + size), whose code changed.
void darwin_interp_invalidate(uintptr_t address, size_t size);
// Registers the functions an image of guest code starts, from its LC_FUNCTION_STARTS.
void darwin_interp_image_added(darwin_image *image);
// Makes host libraries reach the methods of the Objective-C classes an image defines through thunks.
void darwin_interp_classes_added(darwin_image *image);
// Turns a fault of the current thread into interpreter work: a host call or return into guest code continues in the
// interpreter, and a fault on guest memory in the interpreter reports the guest instruction. Called from the fault
// handler; returns false when the fault is not the interpreter's.
bool darwin_interp_fault(int signal, siginfo_t *info, ucontext_t *context, darwin_thread *thread);
// The runtime signal handler interrupted the current thread. Returns true when it was interpreting guest code, which
// then handles the runtime's requests at its next safe point.
bool darwin_interp_interrupt(darwin_thread *thread);
// Resumes the guest state in `context` (pc on guest code) in the interpreter once the signal handler returns.
void darwin_interp_redirect(ucontext_t *context);
// Fills `registers` with the guest registers of `thread` while the interpreter runs it. Returns false otherwise.
bool darwin_interp_thread_state(darwin_thread *thread, const struct __darwin_arm_thread_state64 *host,
                                struct __darwin_arm_thread_state64 *registers);
// For frame walkers: whether `frame` is a frame record of a native call of interpreted code, and the address its
// callee returns to.
bool darwin_interp_shadow_frame(uintptr_t frame);
// The same for the shadow stack of `thread`, which may be another, suspended, thread.
bool darwin_interp_thread_shadow_frame(const darwin_thread *thread, uintptr_t frame);
bool darwin_interp_return_address(uintptr_t address);
// Return addresses that arm64e code saves in frame records are signed on hosts whose IB key is enabled.
static inline uintptr_t darwin_strip_code(uintptr_t address) {
    __asm__(".arch_extension pauth\n\txpaci %0" : "+r"(address));
    return address;
}
void darwin_interp_thread_exit(darwin_thread *thread);
void darwin_interp_global_init(void);
[[noreturn]] void darwin_guest_fault(int signal, uintptr_t address, uintptr_t pc, uintptr_t lr, uintptr_t fp);

// MARK: - Domain

typedef struct {
    uintptr_t base;
    size_t size;
    // Reserved by the domain itself rather than by an image.
    bool owned;
} darwin_region;

typedef struct darwin_version {
    uintptr_t *shadows;
    size_t shadow_count;
} darwin_version;

// The address space shared by a process and the forks that have not exec'd yet. Each member keeps its own version of
// the memory; only the owner's version is mapped, and only threads of the owner may touch it.
struct darwin_domain {
    darwin_container *container;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    uint32_t refs;
    uint32_t members;
    // Guarded by `lock`.
    darwin_process *owner;
    uint32_t waiters;
    darwin_region *regions;
    size_t region_count;
    uintptr_t arena;
    darwin_libc *libc;
    darwin_image **images;
    size_t image_count;
    darwin_image *main_image;
    uint32_t next_tlv_key;
    // MAP_SHARED mappings, which live outside the regions so that every member sees the same pages. Guarded by `lock`.
    struct darwin_mapping *mappings;
    // The queue that guest images of the domain bind as the main queue, and its reference count before it was pinned
    // (darwin_dispatch.c).
    void *main_queue;
    int main_queue_xref_cnt;
    darwin_domain *next;
};

darwin_domain *darwin_domain_create(darwin_container *container, char **error_message);
// Reserves a new region of at least `size` bytes; returns 0 when the address space is exhausted.
uintptr_t darwin_domain_grow(darwin_domain *domain, size_t size);
void darwin_domain_add_region(darwin_domain *domain, uintptr_t base, size_t size);
// Maps the version of `process` in place of the current owner's. Called with the domain lock held.
void darwin_domain_switch_locked(darwin_domain *domain, darwin_process *process);
// Saves the parent's version and makes the live mapping the child's. Called with the domain lock held.
bool darwin_domain_snapshot_locked(darwin_process *parent, darwin_process *child, char **error_message);
// Drops the membership of `process`, which no longer refers to `domain`.
void darwin_domain_leave(darwin_domain *domain, darwin_process *process);
// Destroys a domain that no process has joined.
void darwin_domain_discard(darwin_domain *domain);
// Shared mappings follow membership: a fork maps everything its parent maps, a member that leaves unmaps its own.
// Called with the domain lock held.
void darwin_mappings_fork_locked(darwin_domain *domain, darwin_process *parent, darwin_process *child);
void darwin_mappings_leave_locked(darwin_domain *domain, darwin_process *process);
void darwin_mappings_visit_locked(darwin_domain *domain, darwin_process *process,
                                  void (*visit)(void *context, uintptr_t base, size_t size), void *context);

// MARK: - Domain heap

void darwin_heap_init(darwin_domain *domain);
void *darwin_heap_alloc(darwin_domain *domain, size_t size, size_t alignment);
void darwin_heap_free(darwin_domain *domain, void *pointer);
size_t darwin_heap_size(darwin_domain *domain, const void *pointer);
bool darwin_heap_contains(darwin_domain *domain, const void *pointer);
void *darwin_pages_alloc(darwin_domain *domain, size_t size);
// Frees any page-aligned part of one or more page allocations.
void darwin_pages_free(darwin_domain *domain, void *pointer, size_t size);
// Whether every page of the range belongs to page allocations of the heap.
bool darwin_pages_owned(darwin_domain *domain, const void *pointer, size_t size);
size_t darwin_heap_used(darwin_domain *domain);

// MARK: - Loader

typedef struct {
    char segname[16];
    uint64_t vmaddr;
    uint64_t vmsize;
    uint64_t fileoff;
    uint64_t filesize;
    uint32_t initprot;
} darwin_segment;

typedef enum {
    DARWIN_DEP_IMAGE,
    DARWIN_DEP_LIBSYSTEM,
    DARWIN_DEP_HOST,
    DARWIN_DEP_MISSING,
} darwin_dep_kind;

typedef struct {
    darwin_dep_kind kind;
    darwin_image *image;
    darwin_host_library *host;
    const char *name;
    bool weak;
    bool reexport;
    // An upward link does not order initializers: the dependency may be initialized after the image.
    bool upward;
} darwin_dep;

// How long an image stays mapped. Images that register classes, categories, protocols or Swift metadata with the
// host runtimes can never be unmapped, since the runtimes keep pointers into them.
typedef enum : uint8_t {
    // Defines nothing for the runtimes (clang, ld, lipo): private to its domain and unmapped with it.
    DARWIN_IMAGE_TRANSIENT,
    // Defines runtime metadata: kept mapped once loaded, and leased to one domain at a time. A domain that loads the
    // same file (by UUID and path) again reuses a free copy, whose data returns to its state as committed and whose
    // imports that refer to per-domain images and state are rebound. While every copy is leased, a copy is added if
    // memory for guest images has room to spare or an ancestor process holds one; otherwise the domain waits for one.
    DARWIN_IMAGE_POOLED,
    // Defines runtime metadata that must exist once (frameworks, plug-ins, bundles, categories on classes of other
    // images): a single copy shared by every domain, whose dependencies are resident too. A resident executable is
    // leased to one domain at a time, and other domains wait for it.
    DARWIN_IMAGE_RESIDENT,
} darwin_image_tier;

struct darwin_image {
    // The domain the image belongs to; for a pooled image the domain that holds its lease, for a resident image the
    // domain that loaded it first.
    darwin_domain *domain;
    char *path;
    char *host_path;
    // LC_ID_DYLIB of a dylib, which later loads by that name reuse.
    const char *install_name;
    // The file, which later loads through another path (a symlink or hard link) reuse.
    dev_t dev;
    ino_t ino;
    uint8_t *file;
    size_t file_size;
    const uint8_t *slice;
    size_t slice_size;
    const struct mach_header_64 *header;
    darwin_segment *segments;
    uint32_t segment_count;
    struct section_64 *sections;
    uint32_t section_count;
    uint64_t vm_base;
    uintptr_t base;
    size_t size;
    // The pages that hold executable segments, in ascending order. The other pages hold data.
    darwin_range *code;
    uint32_t code_count;
    uint8_t *staging;
    darwin_dep *deps;
    uint32_t dep_count;
    char **rpaths;
    uint32_t rpath_count;
    const uint8_t *exports;
    uint32_t exports_size;
    const struct linkedit_data_command *chained_fixups;
    const struct dyld_info_command *dyld_info;
    uint64_t entry_offset;
    uint32_t tlv_key;
    uint64_t tlv_start;
    uint64_t tlv_size;
    uint64_t tlv_init_size;
    uint64_t eh_frame;
    uint64_t eh_frame_size;
    uint64_t unwind_info;
    uint64_t unwind_info_size;
    // Registers with libobjc (and so with the Swift runtime): defines classes, categories, protocols or Swift metadata.
    bool has_objc;
    // Defines a category on a class of another image.
    bool external_categories;
    // Loaded as the code of a bundle (NSBundle, CFBundle).
    bool bundle;
    bool has_uuid;
    uint8_t uuid[16];
    // The macOS release the image requires and the SDK it was built with (LC_BUILD_VERSION or LC_VERSION_MIN_MACOSX),
    // as xxxx.yy.zz in nibbles; 0 when it names none.
    uint32_t minimum_version;
    uint32_t sdk_version;
    darwin_image_tier tier;
    // The domain that holds a pooled image or a resident executable, guarded by the pool lock.
    darwin_domain *lease;
    // Domains that hold a resident image, guarded by the pool lock.
    uint32_t users;
    // For an image that processes take in turn: its writable data as committed, at the offsets of the image, which
    // each later lease starts from but for the `kept` ranges, which the Objective-C and Swift runtimes own.
    uint8_t *pristine;
    darwin_range *kept;
    uint32_t kept_count;
    // The image was reused by the load in progress and relinks to the domain's images.
    bool reused;
    bool initialized;
    bool committed;
    bool visiting;
};

// dyld notifications, implemented with the dyld API. `images_added` reports every image of one load (exec or dlopen)
// in load order once all are bound and committed and before any initializer runs; `image_initializing` precedes the
// initializers of one image, after those of its non-upward dependencies; `images_removed` follows the terminators of
// images that dlclose unloads and precedes their unmapping.
void darwin_dyld_images_added(darwin_domain *domain, darwin_image *const *images, size_t count);
void darwin_dyld_image_initializing(darwin_domain *domain, darwin_image *image);
void darwin_dyld_images_removed(darwin_domain *domain, darwin_image *const *images, size_t count);

darwin_image *darwin_load_executable(darwin_domain *domain, const char *path, char **error_message);
bool darwin_run_initializers(darwin_domain *domain, int argc, char **argv, char **envp, char **apple);
// Loads, binds and initializes the image at guest `path` and its dependencies, as dlopen(3) does.
darwin_image *darwin_load_library(darwin_domain *domain, const char *path, char **error_message);
// darwin_load_library on behalf of `caller` (or nullptr), whose LC_RPATHs come first in an @rpath search.
darwin_image *darwin_load_library_from(darwin_domain *domain, const char *path, darwin_image *caller,
                                       char **error_message);
// The image of the host's dyld shared cache that guests name by the macOS path `name`, or nullptr when the cache has
// none. A library of the container names the host library it stands in for as its install name after "@host", which
// never refers to a file of the container.
darwin_host_library *darwin_host_library_open(const char *name);
// The macOS path that `name` gives after "@host", or nullptr when it has no such prefix.
const char *darwin_host_library_path(const char *name);
bool darwin_host_library_is(const void *handle);
void *darwin_host_library_handle(const darwin_host_library *library);
// Resolves `name` (with its leading underscore) in `library` for an image of `domain` (nullptr for a resident image).
bool darwin_host_library_lookup(darwin_domain *domain, darwin_host_library *library, const char *name,
                                uintptr_t *address);
// `name` without the Versions directories of its frameworks, as iOS names frameworks.
void darwin_library_flat_name(const char *name, char *out, size_t size);
void darwin_image_unload(darwin_image *image);
// Drops `image` from a domain that goes away: unloads a transient image and gives back the lease or use of a pooled or
// resident one.
void darwin_image_detach(darwin_domain *domain, darwin_image *image);
// darwin_load_library for the code of a bundle, which stays resident.
darwin_image *darwin_load_bundle(darwin_domain *domain, const char *path, char **error_message);
// The image of any domain whose memory holds `address`, for host runtimes asking about guest code and metadata.
darwin_image *darwin_image_find_global(uintptr_t address);
// Whether processes hold the image at the same time, so that none may tear down its state.
bool darwin_image_is_shared(const darwin_image *image);
darwin_image *darwin_image_containing(darwin_domain *domain, uintptr_t address);
bool darwin_image_lookup(darwin_image *image, const char *name, uintptr_t *address);
void darwin_loader_global_init(void);

// MARK: - Symbols

// Resolves a libSystem import for `domain`. Returns false when the symbol is not provided.
// A nullptr `domain` resolves state that libSystem keeps per process (environ, the standard streams, getopt) for
// resident images, which every domain shares: their standard streams write to the descriptors of the calling process.
bool darwin_libsystem_resolve(darwin_domain *domain, const char *name, uintptr_t *address);
// Whether the libSystem import `name` refers to per-process state.
bool darwin_libsystem_is_state(const char *name);
void darwin_symbols_global_init(void);
uintptr_t darwin_missing_symbol(const char *library, const char *name, uint32_t minimum_version);
const char *darwin_missing_symbol_name(uintptr_t address);
bool darwin_missing_symbol_range(uintptr_t address);

// MARK: - Threads

typedef struct {
    struct sigaction actions[NSIG];
} darwin_sigactions;

typedef struct {
    void *base;
    size_t size;
    bool enabled;
} darwin_altstack;

typedef struct {
    void (*function)(void *);
    void *argument;
} darwin_tlv_exit;

typedef struct {
    void *object;
    void (*release)(void *object);
} darwin_held;

struct darwin_thread {
    darwin_process *process;
    // Guarded by the domain lock of the process.
    darwin_thread *next;
    bool running;
    // Suspended where it waits while job control stops the process, without running (see attend_locked in
    // darwin_thread.c).
    bool suspended;
    // When the runtime next looks at the thread again for a request it has not acted on, and how long it waited
    // before.
    uint64_t attend_at;
    uint64_t attend_delay;
    // The hook slot, counted from 1, that the thread last returned from a system call through (see attend_locked);
    // the slot names its thread while the hook lasts. Guarded by the domain lock.
    uint32_t hook;
    // Waits in the runtime for an event or its run, where waking it or the domain condition reaches it.
    _Atomic bool blocked;
    pthread_t pthread;
    uintptr_t host_stack_top;
    uintptr_t host_stack_low;
    void *signal_stack;
    // Registers of the code that the runtime signal handler, running on signal_stack, interrupted.
    _Atomic(const struct __darwin_arm_thread_state64 *) interrupted;
    // Guest stack bounds reported by pthread_get_stackaddr_np and getrlimit.
    uintptr_t stack_top;
    size_t stack_size;
    // Pages this thread allocated for its guest stack, released when it exits.
    void *stack_pages;
    size_t stack_pages_size;
    void **tlv_table;
    uint32_t tlv_capacity;
    void **specifics;
    uint32_t specific_capacity;
    darwin_tlv_exit *tlv_exits;
    size_t tlv_exit_count;
    sigset_t mask;
    sigset_t suspend_mask;
    bool restore_suspend_mask;
    darwin_altstack altstack;
    _Atomic uint64_t pending;
    int wake[2];
    // Futex wait state, guarded by the process sync lock.
    pthread_cond_t sync_cond;
    const void *sync_address;
    bool sync_woken;
    // Register state to resume once an asynchronously delivered signal returns.
    void *restore_frame;
    // Host resources of calls in progress, released if the thread exits out of the calls holding them.
    darwin_held *held;
    uint32_t held_count;
    uint32_t held_capacity;
    // A wait settled an interruption that darwin_call_restarts may restart.
    bool interrupted_restartable;
    // Counts the signal handlers the thread ran, so that a wait learns whether one interrupted it.
    uint64_t handlers_run;
    // Runs the runtime signal handler, which may have interrupted a MIG request of the thread: requests of its own
    // would take the reply.
    bool handling;
    // Message dlerror returns next, owned by the thread and freed with it.
    char *dl_error;
    // Frame records of native calls the interpreter made for the thread, and the interpreter state of its host thread.
    darwin_shadow shadow;
    // The CFRunLoop of the host thread (darwin_dispatch.c).
    void *run_loop;
    struct darwin_interp *interp;
    // The registers of guest code that darwin_async_deliver delivers signals to, which handlers see as their context.
    struct darwin_async_frame *async_frame;
    // A host thread (a dispatch worker, a thread of a host library) that runs as a thread of the process for the
    // duration of darwin_context_run.
    bool borrowed;
    // The innermost darwin_context_run running guest code that host code called on this thread, which exiting the
    // thread returns to so that the host frames below it unwind.
    void *exit_point;
    // The pthread cleanup handlers of the host thread when the exit point was set, those of the frames that stay. Kept
    // here rather than at the exit point, which may be on a stack that is gone when the process ends.
    struct __darwin_pthread_handler_rec *exit_cleanup;
    // Join state, guarded by the container lock.
    bool joinable;
    bool exited;
    void *exit_value;
};

darwin_thread *darwin_thread_current(void);
darwin_process *darwin_process_current(void);
darwin_domain *darwin_domain_current(void);
// Creates and links the record of a new thread of `process`. Called with the domain lock held.
darwin_thread *darwin_thread_create_locked(darwin_process *process);
// The record of the thread that may end `process` for another (see darwin_process_reduce_elsewhere).
darwin_thread *darwin_thread_reaper_create(darwin_process *process);
// Creates the only thread of the fork `child` as a copy of `thread`. Called with the domain lock held.
darwin_thread *darwin_thread_fork_locked(darwin_thread *thread, darwin_process *child);
void darwin_thread_unlink_locked(darwin_thread *thread);

// User and system CPU time in nanoseconds.
typedef struct {
    uint64_t user;
    uint64_t system;
} darwin_cpu_time;

// Adds the CPU time of the current thread to its process before the thread leaves it. Called with the domain lock held.
void darwin_thread_charge_locked(darwin_thread *thread);
// CPU time of the current process: its exited threads and its live threads.
darwin_cpu_time darwin_process_cpu_time(darwin_process *process);
typedef void (*darwin_thread_entry)(darwin_thread *thread, void *argument);
// Starts a host thread for `thread` that runs `entry` once the thread may touch domain memory.
bool darwin_thread_launch(darwin_thread *thread, darwin_thread_entry entry, void *argument);
// Frees an unlinked thread and ends its host thread.
[[noreturn]] void darwin_thread_retire(darwin_thread *thread);
void darwin_threads_global_init(void);

// Marks the current thread as no longer touching domain memory.
void darwin_run_release(darwin_thread *thread);
// Waits until the thread may touch domain memory again. Returns false when the thread must exit instead.
bool darwin_run_acquire(darwin_thread *thread);
// Parks every other thread of the process, which stays in this state until darwin_process_thaw.
void darwin_process_freeze(darwin_thread *thread);
void darwin_process_thaw(darwin_thread *thread);
// Makes every other thread of the process exit and waits until they did. Returns false when another thread is already
// doing so; the caller must then exit.
bool darwin_process_reduce(darwin_thread *thread);
// Ends the process with `status` from a new runtime thread that becomes its reducer, for a thread that runs inside host
// code (an exit point) and so must not wait for the others: host code there may hold what they wait for in host lock
// waits, which the runtime signal leaves alone (see host_wait_of). Returns whether the process ends elsewhere, by the
// new thread or another that ends it already, so that the caller only exits; false when the caller is its last thread.
bool darwin_process_reduce_elsewhere(darwin_thread *thread, int status);
// Starts the reapers that the host could not start before, once something that starting them takes may be free again:
// a thread left a process of the container, or a process was freed. Called with the container lock held.
void darwin_reapers_retry_locked(darwin_container *container);
// Ends the current thread if its process ends, for a thread back from a wait in host code that the runtime signal left
// alone.
void darwin_thread_exit_if_doomed(void);
// Makes `thread` notice a new request: stopping, ending, or a signal to deliver (see attend_locked in
// darwin_thread.c). Called with the domain lock held.
void darwin_thread_kick(darwin_thread *thread);
// Resumes a thread that job control suspended where it waits. Called with the domain lock held.
void darwin_thread_continue_locked(darwin_thread *thread);
// Wakes the thread from interruptible waits.
void darwin_thread_wake(darwin_thread *thread);
// Exits the current thread on its host stack; the process exits with status 0 if it was the last thread.
[[noreturn]] void darwin_thread_exit(void);
void darwin_thread_free(darwin_thread *thread);
// Container ticker that retries requests for threads that were in runtime code when first asked.
void darwin_ticker_notify(darwin_container *container);
void darwin_ticker_notify_locked(darwin_container *container);
// Wakes the ticker once it started, taking no lock.
void darwin_ticker_wake(darwin_container *container);
void darwin_ticker_stop(darwin_container *container);

// Runs `function(argument)` on the host stack of the current thread.
void darwin_call_on_host_stack(void (*function)(void *), void *argument);
// Waits with the current thread released, on host-stack copies of the argument. `wait` returns true when done.
typedef bool (*darwin_wait_function)(void *argument);
// `argument` points to `size` bytes (at most 256) that `wait` may read and update.
bool darwin_block(darwin_wait_function wait, void *argument, size_t size);
// Runs `function(argument)`, runtime code that waits in host library code for guest code, as guest code calling that
// library would: the runtime signal handles the thread waiting there as it does in guest code where the wait
// qualifies (see host_wait_of in darwin_thread.c). The caller and `function` hold nothing.
void darwin_host_call(void (*function)(void *), void *argument);
// Calls guest code: the function that is its first argument, with the arguments that follow. Runtime code calls guest
// code through it, so that a host wait that guest code tail-calls, leaving no frame of its own, still returns to a call
// of guest code that the runtime signal recognizes. Cast to the function type of the call with DARWIN_GUEST_CALL; guest
// code takes at most seven arguments in registers this way.
void darwin_guest_call(void);
#define DARWIN_GUEST_CALL(type) ((type)(uintptr_t)darwin_guest_call)

static inline void darwin_guest_call_function(void (*function)(void *), void *argument) {
    DARWIN_GUEST_CALL(void (*)(void (*)(void *), void *))(function, argument);
}

// The function that runs the block `block`, with the block as its first argument.
static inline const void *darwin_block_function(const void *block) {
    return ((const void *const *)block)[2];
}

// Runs a guest block that takes no arguments.
static inline void darwin_guest_call_block(const void *block) {
    DARWIN_GUEST_CALL(void (*)(const void *, const void *))(darwin_block_function(block), block);
}

// Drops the pthread cleanup handlers of the current host thread that lie on the frames that a jump to `sp`, on one of
// the stacks of `thread`, leaves.
void darwin_cleanup_leave(darwin_thread *thread, uintptr_t sp);

// A signal or exit can abandon a call's frames while it blocks or runs handlers, so host resources that live for one
// call are recorded on the thread, which releases the ones still held when it exits.
void darwin_call_hold(void *object, void (*release)(void *object));
void darwin_call_unhold(void *object);
// Zeroed host memory held by the current call.
void *darwin_call_alloc(size_t size);
void darwin_call_free(void *pointer);
void darwin_thread_drop_held(darwin_thread *thread);

// Futex over a 32-bit word of domain memory, private to the current process.
typedef enum {
    DARWIN_FUTEX_WOKEN,
    DARWIN_FUTEX_CHANGED,
    DARWIN_FUTEX_TIMEOUT,
    DARWIN_FUTEX_INTERRUPTED,
} darwin_futex_result;

void darwin_semaphores_free(darwin_process *process);

darwin_futex_result darwin_futex_wait(_Atomic uint32_t *address, uint32_t expected, const struct timespec *deadline);
void darwin_futex_wake(_Atomic uint32_t *address, uint32_t count);

// Waits with the current thread released until host code elsewhere sets `*done` and then wakes the thread with
// darwin_thread_wake. Signal handlers run meanwhile, and the end of the process ends the wait with the thread.
void darwin_wait_flag(_Atomic bool *done);

// MARK: - Process

typedef enum {
    DARWIN_PROCESS_RUNNING,
    DARWIN_PROCESS_ZOMBIE,
} darwin_process_state;

struct darwin_process {
    darwin_container *container;
    pid_t pid;
    pid_t ppid;
    pid_t pgid;
    pid_t sid;
    darwin_process_state state;
    int status;
    // Spawned by the host API; the host reaps it.
    bool host_child;
    void *host_context;
    darwin_domain *domain;
    darwin_version version;
    darwin_thread *main_thread;
    // Guarded by the domain lock.
    darwin_thread *threads;
    uint32_t thread_count;
    uint32_t running;
    // A thread that holds the other threads parked (fork) or makes them exit (exit, exec).
    darwin_thread *freezer;
    darwin_thread *reducer;
    // The record of the thread that ends the process for a thread that may not wait for the others (see
    // darwin_process_reduce_elsewhere), allocated with the process so that ending it needs no allocation; the status
    // it ends the process with; and whether the host could not start it yet. Changed with the container and domain
    // locks held.
    darwin_thread *reaper;
    bool reap_pending;
    int reap_status;
    // Threads that are ending and past their last look at the process, but still counted (see
    // thread_exit_on_host_stack).
    uint32_t leaving;
    // Another member waits for the domain; threads park so that it can switch.
    bool preempted;
    // Stopped by job control until SIGCONT.
    bool stopped;
    // Job control notifications for the parent, guarded by the container lock.
    int stop_signal;
    bool stop_reported;
    // A continue not yet reported to waitpid(WCONTINUED).
    bool continued;
    pthread_mutex_t sync_lock;
    darwin_thread *sync_waiters_head;
    // Mach semaphores of the task, guarded by `sync_lock`.
    darwin_semaphore *semaphores;
    mach_port_name_t semaphore_names;
    // Mach receive ports of the task, guarded by `sync_lock`.
    darwin_port *ports;
    mach_port_name_t port_names;
    pthread_mutex_t fd_lock;
    darwin_file **fds;
    uint8_t *fd_flags;
    // The working directory, nullptr for the root.
    darwin_file *cwd;
    mode_t umask;
    // Replaced as a whole by the process's own threads, under the container lock. Replaced credentials stay alive
    // until the process is freed, so the process's threads use them without taking references.
    _Atomic(struct darwin_cred *) cred;
    struct darwin_cred **cred_history;
    uint32_t cred_history_count;
    darwin_sigactions signals;
    _Atomic uint64_t pending;
    // ITIMER_REAL deadline in CLOCK_MONOTONIC nanoseconds, guarded by the container lock.
    uint64_t alarm_deadline;
    uint64_t alarm_interval;
    // Controlling terminal of the session leader, guarded by the container lock.
    struct darwin_tty *tty;
    // Arguments of the last exec as one allocation, and the executable name; guarded by the container lock.
    char **command_line;
    char name[17];
    struct timeval start_time;
    // CPU time of exited threads, guarded by the domain lock.
    darwin_cpu_time exited_time;
    // CPU time of reaped children and their reaped descendants, guarded by the container lock.
    darwin_cpu_time children_time;
    // Host command that runs as the process instead of guest code, guarded by the container lock.
    struct swipterm_darwin_invocation *invocation;
    // Unique among the processes of all containers, unlike the pid.
    uint64_t serial;
    // Dispatch queues of the process (darwin_dispatch.c), created on first use.
    struct darwin_dispatch *dispatch;
    // Foundation state of the process (darwin_foundation_threads.m), created on first use.
    struct darwin_foundation *foundation;
    // The objects that container libraries keep for the process (darwin_objc.m), created on first use.
    struct __CFDictionary *objects;
    // The sandbox profile that sandbox_init(3) applied to the process or its ancestors, nullptr for none. Replaced
    // only by the process's own threads; a replacement keeps the previous profile alive.
    _Atomic(darwin_sandbox *) sandbox;
    darwin_process *next;
};

typedef struct darwin_mounts darwin_mounts;
typedef struct darwin_command darwin_command;

// The macOS identity that containers present to guests, derived from the host's release.
typedef struct {
    char product_name[64];
    // The reported release, which is at least the oldest release with the prebuilt packages Homebrew installs.
    char product_version[32];
    char build_version[32];
    char ios_support_version[32];
    // product_version packed as major << 16 | minor << 8 | patch.
    uint32_t version;
    // The release whose interfaces the host libraries provide, which availability checks compare against.
    uint32_t abi_version;
    char kernel_release[32];
    char kernel_version[256];
    char machine[32];
    char model[32];
    char cpu_brand[64];
} darwin_identity;

struct darwin_container {
    char *hostname;
    struct timespec boot_time;
    swipterm_darwin_callbacks callbacks;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    pid_t next_pid;
    darwin_process *processes;
    darwin_domain *domains;
    uint32_t live_processes;
    uint32_t live_domains;
    // Guarded by `lock`. The mount table is immutable; mount and unmount replace it.
    darwin_mounts *mounts;
    // Every mount ever made, including unmounted ones, which nodes and files may still refer to. Guarded by `lock`.
    struct darwin_mount *mount_list;
    uint32_t next_device;
    // Users and groups read from the directory, reloaded when it changes. Guarded by `directory_lock`.
    struct darwin_directory *directory;
    pthread_mutex_t directory_lock;
    darwin_command *commands;
    pthread_t ticker;
    bool ticker_started;
    bool ticker_stopping;
    // Wakes the ticker; signaled without locks.
    semaphore_t ticker_semaphore;
    // Processes whose reaper the host could not start yet (see darwin_reapers_retry_locked).
    uint32_t reaps_pending;
    // Drops TCP connections that carry the device pairing protocols of lockdownd and remotepairingd.
    bool blocks_device_pairing;
};

// Process table, all guarded by the container lock.
darwin_process *darwin_process_find_locked(darwin_container *container, pid_t pid);
// Stores the domains of up to `capacity` ancestors of `process`, nearest first, and returns how many it stored.
size_t darwin_process_ancestor_domains(darwin_process *process, darwin_domain **domains, size_t capacity);

// MARK: - Signals

// Posts `signal` to the process; `thread` directs it to one thread. Called with the container lock held.
void darwin_signal_post_locked(darwin_process *process, darwin_thread *thread, int signal);
// Posts `signal` to the processes that `pid` selects as for kill(2), on behalf of `sender`.
int darwin_signal_send(darwin_process *sender, pid_t pid, int signal);
// Posts to every process of the group. Called with the container lock held.
void darwin_signal_group_locked(darwin_container *container, pid_t pgid, int signal);
// Runs default actions and handlers of the deliverable signals. Only called where the thread holds no call resources
// (see darwin_call_hold), so a handler may longjmp. Returns whether every handler that ran had SA_RESTART.
bool darwin_signals_deliver(void);
// For a wait that signals interrupted while its call holds resources: applies default actions, exits and parking,
// and returns whether signals with handlers remain. The call then fails with EINTR up to its darwin_call_restarts,
// which runs them; `restartable` lets that restart the call.
bool darwin_signals_settle(bool restartable);
// Ends a call where it returns to the guest, holding nothing: runs pending handlers. Returns whether the call, which
// failed with `error` (0 for none), restarts because a restartable wait was interrupted and the handlers allow it.
bool darwin_call_restarts(int error);
uint64_t darwin_signals_deliverable(darwin_thread *thread);
// Whether a deliverable signal or an exit request should interrupt the current wait.
bool darwin_signal_interrupts(darwin_thread *thread);
// Whether the thread must stop touching domain memory or exit. Called with the domain lock held.
bool darwin_thread_held_locked(darwin_thread *thread);
bool darwin_thread_doomed_locked(darwin_thread *thread);
// Handles DARWIN_SIGNAL_RUNTIME for the current thread.
void darwin_signal_runtime(void *context);
void darwin_signals_reset_on_exec(darwin_process *process);
// Notifies the parent that the process stopped or continued. Called with the container lock held.
void darwin_process_report_stop_locked(darwin_process *process);
// Applies the job control effect of posting `signal` to the process. Called with the container lock held.
void darwin_process_job_control_locked(darwin_process *process, int signal);
// Container timers driven by the ticker. Called with the container lock held; returns the next deadline or 0.
uint64_t darwin_alarms_fire_locked(darwin_container *container, uint64_t now);

// A program that the runtime starts on its own, as launchd starts jobs: a process of no parent.
typedef struct {
    const char *path;
    char *const *argv;
    char *const *envp;
    // Working directory, or nullptr for the root.
    const char *directory;
    // Guest paths that descriptors 0 to 2 open.
    const char *stdio[3];
} darwin_launch;

// Starts `launch` as `cred`, which it takes. `started` learns the pid before the process runs. Returns 0 or an errno
// value and a message.
int darwin_process_launch(darwin_container *container, struct darwin_cred *cred, const darwin_launch *launch,
                          void (*started)(void *context, pid_t pid), void *context, char **error_message);
// Ends the process of `thread`, its last thread, with a wait status. Runs on the host stack.
[[noreturn]] void darwin_process_finish(darwin_thread *thread, int status);
[[noreturn]] void darwin_process_exit(int status);
[[noreturn]] void darwin_process_terminate(int signal, const char *message);
int darwin_exec(const char *path, char *const argv[], char *const envp[]);

// MARK: - Files

typedef struct darwin_waitqueue {
    pthread_mutex_t lock;
    struct darwin_waiter *head;
} darwin_waitqueue;

// A thread waiting for readiness of one or more files.
typedef struct darwin_waiter {
    darwin_thread *thread;
    struct darwin_waiter *next;
} darwin_waiter;

void darwin_waitqueue_init(darwin_waitqueue *queue);
void darwin_waitqueue_add(darwin_waitqueue *queue, darwin_waiter *waiter);
void darwin_waitqueue_remove(darwin_waitqueue *queue, darwin_waiter *waiter);
// Wakes every waiter so that it re-evaluates readiness.
void darwin_waitqueue_wake(darwin_waitqueue *queue);

typedef struct darwin_file_ops {
    // Returns -1 with errno EAGAIN when the call would block; the generic layer then waits for readiness.
    ssize_t (*read)(darwin_file *file, void *buffer, size_t size);
    ssize_t (*write)(darwin_file *file, const void *buffer, size_t size);
    // Returns the subset of `events` that is ready now, plus POLLHUP/POLLERR.
    short (*poll)(darwin_file *file, short events);
    // Queue that is woken when readiness may have changed, for files without a host descriptor to poll.
    darwin_waitqueue *(*waitqueue)(darwin_file *file);
    // Returns -1 with errno ENOTTY for requests the file does not handle.
    int (*ioctl)(darwin_file *file, unsigned long request, void *argument);
    void (*release)(darwin_file *file);
    // fstat(2) for files without a host descriptor.
    int (*stat)(darwin_file *file, struct stat *info);
    // lseek(2) and pread(2) for seekable files without a host descriptor.
    off_t (*seek)(darwin_file *file, off_t offset, int whence);
    ssize_t (*pread)(darwin_file *file, void *buffer, size_t size, off_t offset);
} darwin_file_ops;

typedef struct darwin_mount darwin_mount;

// An open file description.
typedef struct darwin_pairing darwin_pairing;

struct darwin_file {
    _Atomic uint32_t refs;
    const darwin_file_ops *ops;
    // Host descriptor backing the file, or -1.
    int fd;
    int flags;
    // The mount that holds a host file opened from the namespace; its guest path follows the host file.
    darwin_mount *mount;
    // Guest path of a namespace object without a host descriptor, such as a device or a synthesized directory.
    char *path;
    // Host-descriptor reads and writes may block, so they wait with the thread released.
    bool stream;
    bool fifo;
    // The host descriptor is non-blocking, so host reads and writes report EAGAIN themselves.
    bool host_nonblock;
    // F_SETNOSIGPIPE or SO_NOSIGPIPE: EPIPE does not raise SIGPIPE.
    bool nosigpipe;
    // SO_RCVTIMEO and SO_SNDTIMEO in milliseconds, 0 for none.
    int receive_timeout_ms;
    int send_timeout_ms;
    void *object;
    // Inspection of a TCP connection that may reach lockdownd or remotepairingd, when the container blocks them.
    struct darwin_pairing *pairing;
};

extern const darwin_file_ops darwin_host_file_ops;

// Whether the next `size` bytes of the stream of `file`, sent or received in `vectors`, show the device pairing
// protocols, in which case the connection is shut down and errno is ECONNRESET.
bool darwin_pairing_blocks(darwin_file *file, bool received, const struct iovec *vectors, int count, size_t size);
extern const darwin_file_ops darwin_kqueue_ops;

// Wraps a host descriptor; the file owns `fd`. `mount` is the mount it was opened from, if any.
darwin_file *darwin_file_create(int fd, int flags, darwin_mount *mount);
darwin_file *darwin_file_create_object(const darwin_file_ops *ops, void *object, int flags, const char *path);
darwin_file *darwin_file_retain(darwin_file *file);
void darwin_file_release(darwin_file *file);
int darwin_fd_install(darwin_process *process, darwin_file *file, int minimum, bool cloexec);
// Returns a retained file the caller owns, or nullptr with errno EBADF. For keeping the file past the call.
darwin_file *darwin_fd_get(darwin_process *process, int fd);
// The host descriptor behind the descriptor `fd` of the current process, for host libraries that take descriptors, or
// -1 with errno EBADF when the file has none. Threads of no process pass host descriptors.
int darwin_fd_host(int fd);
// A close-on-exec duplicate of the host descriptor behind `fd`, which the caller owns, or -1 with errno EBADF: for host
// libraries that keep descriptors past the call, which the guest may close meanwhile.
int darwin_fd_host_dup(int fd);
// Returns a reference held by the current call (see darwin_call_hold), or nullptr with errno EBADF.
darwin_file *darwin_fd_borrow(darwin_process *process, int fd);
// Makes an owned reference one held by the current call.
void darwin_file_hold(darwin_file *file);
// Ends a reference held by the current call.
void darwin_file_put(darwin_file *file);
void darwin_fd_close_all(darwin_process *process);
void darwin_fd_close_on_exec(darwin_process *process);
void darwin_fd_copy(darwin_process *from, darwin_process *to);
int darwin_fd_close_in(darwin_process *process, int fd);
// Returns 0 or an errno value.
int darwin_fd_dup2_in(darwin_process *process, int fd, int other);
ssize_t darwin_file_read(darwin_file *file, void *buffer, size_t size);
ssize_t darwin_file_write(darwin_file *file, const void *buffer, size_t size);
ssize_t darwin_fd_read(int fd, void *buffer, size_t size);
ssize_t darwin_fd_write(int fd, const void *buffer, size_t size);
int darwin_fd_close(int fd);

typedef struct {
    darwin_file *file;
    short events;
    short revents;
} darwin_poll_entry;

// Waits until one of the files is ready or `timeout_ms` (-1 forever) passes. Returns the number of ready entries,
// or -1 with errno EINTR when a signal interrupted the wait.
int darwin_files_poll(darwin_poll_entry *entries, size_t count, int timeout_ms);
// Waits until `file` may be ready for `events`, running the handlers of signals that interrupt the wait. Returns 0 when
// the caller should retry, or -1 with errno EINTR (a handler without SA_RESTART, or `restartable` is false) or EAGAIN
// (`timeout_ms` passed; -1 waits forever).
int darwin_file_wait(darwin_file *file, short events, int timeout_ms, bool restartable);
// darwin_file_wait for a blocking transfer that started at `start` (CLOCK_MONOTONIC nanoseconds), bounded by the file's
// SO_RCVTIMEO (POLLIN) or SO_SNDTIMEO (POLLOUT).
int darwin_file_wait_io(darwin_file *file, short events, uint64_t start);
// Raises SIGPIPE for a write that failed with EPIPE unless the file suppresses it.
void darwin_file_sigpipe(darwin_file *file);

// Advisory locks (darwin_lock.c). fcntl lock commands, with `argument` pointing to a struct flock.
int darwin_lock_fcntl(darwin_process *process, darwin_file *file, int command, void *argument);
// Drops the POSIX locks that `process` holds on the file that `file` refers to.
void darwin_locks_fd_closed(darwin_process *process, darwin_file *file);
// Drops the flock and OFD locks of an open file description that is going away.
void darwin_locks_file_released(darwin_file *file);

// kqueue (darwin_event.c).
void darwin_kqueues_fd_closed(darwin_process *process, int fd);
// Records a signal posted to `process` for EVFILT_SIGNAL. Called with the container lock held.
void darwin_event_signal_locked(darwin_process *process, int signal);
// Fires EVFILT_PROC NOTE_EXIT for a process that just became a zombie. Called with the container lock held.
void darwin_event_exit_locked(darwin_process *process);
void darwin_ports_free(darwin_process *process);

// MARK: - Credentials

enum : uint32_t {
    DARWIN_NGROUPS = 16,
    // Files that the data layer records no owner for belong to the first user and the staff group, as on a Mac.
    DARWIN_DATA_OWNER = 501,
    DARWIN_DATA_GROUP = 20,
};

// Immutable credentials of a process, shared by reference.
typedef struct darwin_cred {
    _Atomic uint32_t refs;
    // Effective, real and saved user IDs.
    uid_t uid;
    uid_t ruid;
    uid_t svuid;
    gid_t rgid;
    gid_t svgid;
    // groups[0] is the effective group ID.
    uint32_t ngroups;
    gid_t groups[DARWIN_NGROUPS];
    // Audit user ID and login name: the user that logged in.
    uid_t auid;
    char login[256];
    // The IDs changed since the last exec, as issetugid(2) reports.
    bool sugid;
} darwin_cred;

typedef struct {
    uid_t uid;
    gid_t gid;
    // Including the file type.
    mode_t mode;
} darwin_attr;

// Credentials of a login as `uid` with `groups`, whose first entry is the primary group.
darwin_cred *darwin_cred_create(uid_t uid, const gid_t *groups, uint32_t ngroups);
darwin_cred *darwin_cred_retain(darwin_cred *cred);
void darwin_cred_release(darwin_cred *cred);
// Valid for as long as the current process lives.
const darwin_cred *darwin_cred_current(void);
const darwin_cred *darwin_process_cred(const darwin_process *process);
// Replaces the credentials of `process`, taking ownership of `cred`. Called by a thread of the process or before it
// runs.
void darwin_process_set_cred(darwin_process *process, darwin_cred *cred);
bool darwin_cred_member(const darwin_cred *cred, gid_t gid);
// Whether `cred` (`effective` IDs, or the real ones as access(2) uses) grants `mode` (R_OK, W_OK, X_OK) on a file.
bool darwin_cred_permits(const darwin_cred *cred, const darwin_attr *attr, int mode, bool effective);
// Whether a process with `sender` credentials may signal one with `target` credentials, as kill(2) checks.
bool darwin_cred_can_signal(const darwin_cred *sender, const darwin_cred *target);
// The credentials that executing a file with `attr` gives a process with `cred`, applying its set-user-ID and
// set-group-ID bits. Returns nullptr when they stay the same.
darwin_cred *darwin_cred_exec(const darwin_cred *cred, const darwin_attr *attr);

// MARK: - Process file system state

// Gives `process` the descriptors, working directory, file mode creation mask and credentials of `parent` (fork,
// spawn), or for a process the host spawns (`parent` nullptr) none, the root, 022 and `cred`, which it takes.
void darwin_fs_process_init(darwin_process *process, darwin_process *parent, darwin_cred *cred);
// Applies an exec: closes close-on-exec descriptors and installs `cred`, which it takes, unless nullptr.
void darwin_fs_process_exec(darwin_process *process, darwin_cred *cred);
// Closes every descriptor and leaves the working directory, as exit does.
void darwin_fs_process_exit(darwin_process *process);
// Frees the rest once the process record goes away.
void darwin_fs_process_free(darwin_process *process);

// MARK: - Namespace

typedef enum {
    // A file of a mount, which need not exist.
    DARWIN_NODE_HOST,
    // A directory that exists only in the namespace: /dev, /dev/fd, or an ancestor of a mount point whose directory
    // went away from the host.
    DARWIN_NODE_DIRECTORY,
    DARWIN_NODE_DEVICE,
    // /dev/fd/`descriptor`.
    DARWIN_NODE_DESCRIPTOR,
    DARWIN_NODE_SYMLINK,
    // A missing name inside /dev.
    DARWIN_NODE_MISSING,
} darwin_node_kind;

typedef enum {
    // Owners and permissions that the host file cannot carry live in an extended attribute of the file.
    DARWIN_METADATA_XATTR,
    // Every file belongs to the mount's owner and ownership changes are ignored, as on external storage.
    DARWIN_METADATA_NONE,
    // The system layer's build manifest describes every file.
    DARWIN_METADATA_MANIFEST,
} darwin_metadata;

typedef struct darwin_manifest darwin_manifest;

typedef struct {
    // MNT_RDONLY, MNT_NOSUID.
    uint32_t flags;
    darwin_metadata metadata;
    // Owner of the files that the host process owns and that record no other.
    uid_t owner;
    gid_t group;
    const darwin_manifest *manifest;
    // The path in the manifest of the mounted system directory, empty for the system's root.
    const char *manifest_prefix;
    // The runtime makes mount points in it although guests cannot write to it, as macOS makes the root entries of
    // synthetic.conf.
    bool mount_points;
    // Part of the root file system, as the directories of the macOS system volume are: shares its device and
    // statistics and is no mount of its own.
    bool root_volume;
} darwin_mount_options;

struct darwin_mount {
    // Canonical guest path of the mount point, empty for the root.
    char *guest;
    size_t guest_length;
    // Canonical host path of the mounted directory or file.
    char *host;
    size_t host_length;
    // The mounted directory, or the directory that holds the mounted file.
    int fd;
    // The mount's root relative to `fd`: "." for a directory, the name of a file.
    char *leaf;
    bool directory;
    // st_dev of the mount's files as guests see them.
    dev_t device;
    fsid_t host_fsid;
    darwin_mount_options options;
    // The mount whose file system this is: the root mount for parts of the root volume, otherwise this one.
    darwin_mount *volume;
    // Host paths of the mount point and the ancestors that the runtime made for it, innermost first.
    char **made;
    size_t made_count;
    // The host file system keeps the metadata marker flag, so files without it need no attribute lookup.
    bool marker;
    darwin_mount *next;
};

typedef struct darwin_device darwin_device;

// A resolved guest path.
typedef struct {
    darwin_node_kind kind;
    darwin_mount *mount;
    // Host path relative to `mount->fd`, with no symbolic links before the last component.
    char rel[DARWIN_PATH_MAX];
    // lstat(2) of the host file, valid when it exists.
    bool exists;
    struct stat host;
    // The guest attributes of the host directory that holds the node, when there is one in the same mount.
    bool has_parent;
    darwin_attr parent;
    int descriptor;
    const darwin_device *device;
    // Canonical guest path with every symbolic link followed, empty for the root.
    char guest[DARWIN_PATH_MAX];
} darwin_node;

typedef enum {
    // Looks at an existing node.
    DARWIN_ACCESS_READ,
    // Changes the contents of an existing node: needs write permission.
    DARWIN_ACCESS_WRITE,
    // Changes the attributes of an existing node: needs to own it.
    DARWIN_ACCESS_OWNER,
    // Creates the missing node: needs write permission on its directory.
    DARWIN_ACCESS_CREATE,
    // Removes the node from its directory: needs write permission there and, in a sticky directory, ownership.
    DARWIN_ACCESS_REMOVE,
} darwin_access;

// Where host *at() calls find a host node.
typedef struct {
    int fd;
    const char *name;
} darwin_at;

// Resolves `path` relative to `dirfd` of `process` as the *at() calls do, checking search permission with its
// credentials; `follow` applies to the last component. Returns false with errno set.
bool darwin_node_resolve_at(darwin_process *process, int dirfd, const char *path, bool follow, darwin_node *node);
// Resolves the absolute guest `path` for the runtime itself, without permission checks.
bool darwin_namespace_resolve(darwin_container *container, const char *path, bool follow, darwin_node *node);
// Opens the host file behind the absolute guest `path` for the runtime itself. Returns a host descriptor or -1 with
// errno set.
int darwin_namespace_open(darwin_container *container, const char *path, int flags);
// Opens the host file of a host node for the runtime itself; the descriptor can be read and mapped.
int darwin_node_open_host(const darwin_node *node, int flags);
// Checks that `process` may perform `access` on a host node and returns where host *at() calls find it, or fails
// with errno set.
bool darwin_node_at(darwin_process *process, const darwin_node *node, darwin_access access, darwin_at *at);
// The absolute host path of a host node, for host calls that take no directory descriptor. Returns 0 or -1 with errno.
int darwin_node_host_path(const darwin_node *node, char host[PATH_MAX]);
// The guest attributes of an existing host node.
void darwin_node_attr(const darwin_node *node, darwin_attr *attr);
// The guest path of a file opened from the namespace; fails with errno set for other files.
bool darwin_file_guest_path(darwin_file *file, char guest[DARWIN_PATH_MAX]);

// MARK: - Sandbox

darwin_sandbox *darwin_sandbox_retain(darwin_sandbox *sandbox);
void darwin_sandbox_release(darwin_sandbox *sandbox);
// Whether the sandbox of `process` permits the file operation `operation`, such as "file-write-data", on the
// canonical guest path `guest` ("" for the root). Fails with EPERM.
bool darwin_sandbox_permits(darwin_process *process, const char *operation, const char *guest);
// darwin_sandbox_permits for the guest path of the open `file`.
bool darwin_sandbox_permits_file(darwin_process *process, const char *operation, darwin_file *file);
// Finds the guest path under which `container` shows the host file at the canonical path `host`.
bool darwin_guest_path_from_host(darwin_container *container, const char *host, char guest[DARWIN_PATH_MAX]);
// The mount that holds the host file open as `fd`, or nullptr.
darwin_mount *darwin_mount_of_host_fd(darwin_container *container, int fd);
// Mounts `host_path` at `guest_path`. Returns 0 or an errno value.
int darwin_mount_add(darwin_container *container, const char *host_path, const char *guest_path,
                     const darwin_mount_options *options);
int darwin_node_stat(darwin_process *process, const darwin_node *node, struct stat *info);
// access(2): `effective` checks with the effective IDs instead of the real ones.
int darwin_node_access(darwin_process *process, const darwin_node *node, int mode, bool effective);
ssize_t darwin_node_readlink(const darwin_node *node, char *buffer, size_t size);
// Opens the node as open(2) does; returns a file to install or nullptr with errno set.
darwin_file *darwin_node_open(darwin_process *process, const darwin_node *node, int flags, mode_t mode);
int darwin_node_statfs(darwin_container *container, const darwin_node *node, struct statfs *info);
int darwin_file_stat(darwin_file *file, struct stat *info);
int darwin_file_statfs(darwin_container *container, darwin_file *file, struct statfs *info);
typedef void (*darwin_entry_visitor)(void *context, const char *name, uint8_t type, ino_t inode);
// Lists the directory open as `file` as the guest sees it, including mount points and synthesized entries.
bool darwin_directory_list(darwin_process *process, darwin_file *file, darwin_entry_visitor visit, void *context);
void darwin_mounts_free(darwin_container *container);

// The host path that host libraries use for a node of /dev, or of a directory that only the namespace has: the host's
// device for those that behave as the host's do, otherwise the entry of that name in the root layer.
bool darwin_node_device_host_path(darwin_container *container, const darwin_node *node, char host[PATH_MAX]);
// Fills the open directory `directory` with entries named after the devices of /dev, for host libraries, which
// list /dev of the container there. Returns 0 or an errno value.
int darwin_devices_populate(int directory);
// Writes `size` bytes of `content` to the file at `rel` of `directory` unless it already holds them, replacing it
// atomically. Returns 0 or an errno value.
int darwin_file_provide(int directory, const char *rel, const void *content, size_t size, mode_t mode);
// Creates the file at the guest path `guest` with `content`, owned by root with `mode`, unless something is there.
// Fails with EROFS when it is missing from a layer that the runtime does not write to. Returns 0 or an errno value.
int darwin_namespace_provide(darwin_container *container, const char *guest, const void *content, size_t size,
                             mode_t mode);

// MARK: - Metadata

// Guest attributes of a host file of `mount` with host lstat `info`, read through `fd` when it is not -1 and through
// `rel` (relative to `mount->fd`) otherwise.
void darwin_meta_get(const darwin_mount *mount, int fd, const char *rel, const struct stat *info, darwin_attr *attr);
// Gives the host file the guest attributes `attr`: its host permissions and the metadata it records. Returns 0 or -1
// with errno set.
int darwin_meta_set(const darwin_mount *mount, int fd, const char *rel, const struct stat *info,
                    const darwin_attr *attr);
// Turns the host lstat of a file of `mount` into what guests see.
void darwin_meta_stat(const darwin_mount *mount, int fd, const char *rel, struct stat *info);
// Host permissions for a file of guest mode `mode`: the runtime always keeps access to its files.
mode_t darwin_meta_host_mode(mode_t mode);
// Whether guests do not see the extended attribute `name`.
bool darwin_meta_hidden(const char *name);
// The host st_flags bits that guests do not see.
uint32_t darwin_meta_hidden_flags(void);
// Whether the host file system of the directory `fd` keeps the marker flag.
bool darwin_meta_probe_marker(int fd);
// Parses an embedded system manifest, or returns nullptr when it is malformed.
const darwin_manifest *darwin_manifest_load(const void *data, size_t size);

// MARK: - Commands

typedef struct swipterm_darwin_invocation darwin_invocation;

// The file at the path of a command: commands run in the runtime or the host, never from their file.
extern const char darwin_command_stub[];

// Registers the built-in commands. Returns 0 or an errno value.
int darwin_commands_init(darwin_container *container);
void darwin_commands_free(darwin_container *container);
// Prepares running the command registered at the canonical guest path, or returns nullptr when there is none.
darwin_invocation *darwin_invocation_create(darwin_container *container, const char *guest, char *const argv[],
                                            char *const envp[]);
void darwin_invocation_arguments(darwin_invocation *invocation, const char **path, char *const **argv,
                                 char *const **envp);
// Drops an invocation that was never started.
void darwin_invocation_discard(darwin_invocation *invocation);
// Runs the command as `process`, which has no domain and no threads left.
void darwin_invocation_start(darwin_invocation *invocation, darwin_process *process);
// Ends the command because of a terminating signal. Called with the container lock held.
void darwin_invocation_terminate_locked(darwin_invocation *invocation, int signal);
// Reports the terminal size to the command. Called with the container lock held.
void darwin_invocation_resize_locked(darwin_invocation *invocation);
// Records what ps shows for the process.
void darwin_process_set_command_line(darwin_process *process, const char *path, char *const argv[]);
// Makes the process a zombie with a wait status once its threads, domain and descriptors are gone.
void darwin_process_zombify(darwin_process *process, int status);

// MARK: - Identity

void darwin_identity_global_init(void);
// The contents of /System/Library/CoreServices/SystemVersion.plist, or of SystemVersionCompat.plist with `compat`.
const char *darwin_identity_system_version(bool compat);
const darwin_identity *darwin_identity_current(void);
// sysctlbyname(3) against the container's identity and process table.
int darwin_sysctl_name(darwin_container *container, const char *name, void *old, size_t *old_size,
                       const void *new_value, size_t new_size);
// Returns the sysctl name that follows `name` (nullptr for the first) in the order sysctl -a lists them, or nullptr.
const char *darwin_sysctl_next(const char *name);

// MARK: - Terminals

struct darwin_tty;
// Opens the terminal as descriptor `fd` of a process that has not started. Returns 0 or an errno value.
int darwin_tty_install(darwin_process *process, struct darwin_tty *tty, int fd);
// Makes the terminal the controlling terminal of the session that `process` leads. Returns 0 or an errno value.
int darwin_tty_make_controlling(darwin_process *process, struct darwin_tty *tty);
// Opens /dev/tty, the controlling terminal of the process, a terminal of the container by its /dev/ttysNNN path, or
// the master of a new pseudo-terminal for /dev/ptmx. Returns nullptr with errno ENXIO when the process has no controlling terminal, or ENOENT for an unknown terminal.
darwin_file *darwin_tty_open(darwin_process *process, const char *path, int flags);
// Changes the owner of the terminal at /dev/ttysNNN, whose group is always tty; other devices keep theirs (EPERM).
// Returns 0 or -1 with errno set.
int darwin_tty_chown(darwin_process *process, const char *path, uid_t owner, gid_t group);
// Describes the terminal at /dev/ttysNNN. Returns 0 or ENOENT.
int darwin_tty_stat(darwin_container *container, const char *path, struct stat *info);
// Visits the guest paths of the terminals of `container`.
void darwin_tty_visit(darwin_container *container, void (*visit)(void *context, const char *path), void *context);
const char *darwin_tty_name(struct darwin_tty *tty);
// The foreground process group, or 0. Called with the container lock held.
pid_t darwin_tty_foreground_locked(struct darwin_tty *tty);
dev_t darwin_tty_device(struct darwin_tty *tty);
// Whether no member of the group has a parent in another group of the same session. Called with the container lock
// held.
bool darwin_pgrp_orphaned_locked(darwin_container *container, pid_t pgid);
// Applies the session and job control effects of the exit of `process`, already a zombie. Called with the container
// lock held.
void darwin_session_exit_locked(darwin_process *process);
int darwin_fs_open_into(darwin_process *process, int fd, const char *path, int flags, mode_t mode);
int darwin_fs_chdir_into(darwin_process *process, const char *path);
int darwin_fs_fchdir_into(darwin_process *process, darwin_file *file);

// MARK: - System

// Brings the data layer at `data_path` up to the embedded system's template, writes the system's files that the runtime
// knows, lays out the container's root directory in the data layer and mounts it read-only as the root, the
// directories of the system installed at `system_path` on it, and the data layer at the system's firmlinks. Returns 0
// or an errno value and a message.
int darwin_system_mount(darwin_container *container, const char *system_path, const char *data_path,
                        char **error_message);

// MARK: - Directory service

void darwin_users_init(darwin_container *container);
void darwin_users_free(darwin_container *container);

// Credentials of a login as the user `name` of the container's directory, with the groups it lists the user in, or
// nullptr when there is no such user.
darwin_cred *darwin_users_login(darwin_container *container, const char *name);
// Adds a user record to the directory of the data layer at `data_path`, with a password unless `password` is nullptr,
// and to the admin group when `administrator` is set. Returns 0 or an errno value.
int darwin_users_add(const char *data_path, const char *name, const char *real_name, uid_t uid, gid_t primary_gid,
                     const char *home, const char *shell, const char *password, bool administrator);
// The name of the user `uid` in the container's directory.
bool darwin_users_name(darwin_container *container, uid_t uid, char *name, size_t size);
// The home directory of the user `uid` in the container's directory, and its login shell unless `shell` is nullptr.
bool darwin_users_home(darwin_container *container, uid_t uid, char home[DARWIN_PATH_MAX],
                       char shell[DARWIN_PATH_MAX]);
// confstr(3) for the per-user directories: _CS_DARWIN_USER_DIR, _CS_DARWIN_USER_TEMP_DIR and
// _CS_DARWIN_USER_CACHE_DIR of the current effective user, created on first use. Returns 0 for other names.
size_t darwin_confstr_user(int name, char *buffer, size_t size);

// MARK: - libc state

void darwin_libc_init(darwin_domain *domain, const char *path, int argc, char **argv, char **envp);
void darwin_libc_exit(void);
void darwin_libc_thread_locale_apply(void);
void darwin_libc_thread_locale_release(void);
// Returns the dyld-style ProgramVars block passed to image initializers.
const void *darwin_libc_program_vars(darwin_domain *domain);
void darwin_stdio_init(darwin_domain *domain);
void darwin_stdio_flush_all(void);
// Runs destructors of the current thread's pthread keys and thread-local variables.
void darwin_libc_thread_cleanup(void);

// MARK: - Assembly

typedef struct {
    uint64_t x19_x28[10];
    uint64_t fp;
    uint64_t lr;
    uint64_t sp;
    uint64_t d8_d15[8];
} darwin_context;

[[noreturn]] void darwin_context_resume(const darwin_context *context, uint64_t result);
[[noreturn]] void darwin_enter_guest(uintptr_t function, uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3,
                                     uintptr_t stack);
// Calls `function` on `stack`, at whose top it leaves the caller's stack pointer followed by DARWIN_SWITCH_MARK.
void darwin_call_switched(void (*function)(void *), void *argument, uintptr_t stack);
enum : uint64_t {
    DARWIN_SWITCH_MARK = 0x4857535448435753,
};
pid_t darwin_fork_entry(void);
void darwin_tlv_get_addr(void);
void *darwin_tlv_address(void *descriptor, uintptr_t caller);
typedef struct darwin_async_frame {
    struct __darwin_arm_thread_state64 thread_state;
    struct __darwin_arm_neon_state64 neon_state;
} darwin_async_frame;

enum : size_t {
    // The arm64 ABI on Apple platforms lets leaf functions use 128 bytes below sp.
    DARWIN_RED_ZONE = 128,
};

// Entered with x0 and sp pointing at a darwin_async_frame on the guest stack.
void darwin_async_entry(void);
int darwin_setjmp(void *env);
int darwin__setjmp(void *env);
int darwin_sigsetjmp(void *env, int save);
[[noreturn]] void darwin_longjmp(void *env, int value);
// Records the signal mask in a guest jmp_buf, and restores it.
int darwin_jmp_save(void *env, int save);
void darwin_jmp_restore(void *env);

// MARK: - Process context of host threads

// Names a process without keeping it alive: the process may have exited by the time it is used.
typedef struct {
    darwin_container *container;
    pid_t pid;
    uint64_t serial;
} darwin_process_ref;

uint64_t darwin_process_serial_next(void);
// The process of the current thread, or a context naming none.
darwin_process_ref darwin_context_current(void);
// Runs `function(argument)` on the current host thread as a thread of the process `context` names, so that guest code
// that host code calls back (dispatch blocks, Foundation handlers, Swift tasks) reaches its process. Runs it directly
// when the thread already is a thread of that process. Returns false without running it when the process is gone or
// exiting. Exiting the borrowed thread, or the process, returns here.
bool darwin_context_run(darwin_process_ref context, void (*function)(void *), void *argument);
// A heap copy of the block `block` that runs `block` by darwin_context_run in the context of the current process,
// wherever host code invokes it. Returns a retained block, or a copy of `block` on a thread of no process.
void *darwin_context_wrap_block(const void *block);
// Makes the current host thread, of no process, a thread of the process `ref` names until darwin_context_leave.
// Returns false when it cannot.
bool darwin_context_enter(darwin_process_ref ref);
void darwin_context_leave(void);
bool darwin_adopt_enter(uintptr_t return_address, const uintptr_t *frame);
uintptr_t darwin_adopt_leave(void);
// The record that keeps thread-local state of guest code running on the current host thread of no process.
// The process that guest code at `code`, or its interpreter thunk, belongs to when a host thread of no process runs it.
darwin_process_ref darwin_code_process(uintptr_t code);
darwin_thread *darwin_adopt_record(uintptr_t caller);
// Notes the current process as the one host threads of no process most likely run resident guest code for.
void darwin_context_note_resident_user(void);

// MARK: - Dispatch

// Libdispatch for guests (darwin_dispatch.c): every queue a process creates or looks up targets the process's own root
// queue or main queue, which name the process, and the blocks guests submit run in the process's context.
void darwin_dispatch_global_init(void);
// The process whose queue the current host thread runs a work item of, or a context naming none.
darwin_process_ref darwin_dispatch_queue_process(void);
// Runs `function(argument)` on the main thread of the process and returns true when the current work item runs on the
// main queue of a process off that thread; returns false otherwise.
bool darwin_dispatch_main_hop(void (*function)(void *), void *argument);
// Runs the block `block` as the current work item would, on the main thread for the main queue.
void darwin_dispatch_perform(void (^block)(void));
// A block that runs the block `block` once as a work item of the current process wherever host code invokes it: in the
// process, and on its main thread when its queue is the main queue. Returns a retained block.
void *darwin_dispatch_wrap(const void *block);
// darwin_dispatch_wrap for a handler, which runs any number of times.
void *darwin_dispatch_wrap_handler(const void *block);
// Records the run loop of `thread`, the current thread, which exit wakes and which drains the main queue of a main
// thread; and releases it with the thread.
void darwin_dispatch_thread_start(darwin_thread *thread);
void darwin_dispatch_thread_free(darwin_thread *thread);
// The guest main thread drains the main queue from here, as dispatch_main does. Never returns.
[[noreturn]] void darwin_dispatch_main(void);
// The main queue of the current process, which its main thread drains.
void *darwin_dispatch_main_queue(darwin_process *process);
// The run loop of the main thread of the current process, which also drains the main queue.
void *darwin_dispatch_main_run_loop(darwin_process *process);
bool darwin_dispatch_is_main_thread(void);
// Ends the queues of a process that exits. Called once every thread of the process ended.
void darwin_dispatch_process_exit(darwin_process *process);
// Feeds `signal`, posted to `process`, to the signal sources of the process.
void darwin_dispatch_signal_locked(darwin_process *process, int signal);
// The object guest images of `domain` (nullptr for resident images) bind _dispatch_main_q to.
void *darwin_dispatch_domain_main_queue(darwin_domain *domain);
void darwin_dispatch_domain_discard(darwin_domain *domain);
// The main queue of the current process, or nullptr when there is none.
void *darwin_dispatch_current_main_queue(void);
// Fires the DISPATCH_PROC_EXIT sources that watch `process`, once it is a zombie that wait reaps. Called with the
// container lock held.
void darwin_dispatch_exit_locked(darwin_process *process);
// Swift Concurrency hooks (the global and main executors of guest tasks).
void darwin_concurrency_global_init(void);
// The queue that `queue`, as guest code of the current process names it, is: its root queue for none or a global
// queue, its main queue for the main queue.
void *darwin_dispatch_queue_for(void *queue);
// Targets the dispatch object `object` at the root queue of the process `ref` names. Returns false when it is gone.
bool darwin_dispatch_target_root(void *object, darwin_process_ref ref);
// Runs `function(argument)` as a work item of the process `ref` names, from a work item of one of its queues: on its
// main thread for its main queue. Does not run it when the process is gone.
void darwin_dispatch_run(darwin_process_ref ref, void (*function)(void *), void *argument);

// MARK: - XPC

// Connections, endpoints and the services behind them (darwin_xpc.c), which launchd provides on macOS: services that
// launchd job property lists and XPC service bundles in the container declare, launched on demand as processes.

// The program of `process` ends, because it exits (`exiting`) or execs.
void darwin_xpc_program_end(darwin_process *process, bool exiting);

// MARK: - Binding overrides

typedef enum : uint32_t {
    // `address` is a darwin_override_object function, and the import is data rather than code.
    DARWIN_OVERRIDE_PROCESS = 1U << 0,
    // `address` is data, such as a class, that guests bind to without an entry stub.
    DARWIN_OVERRIDE_DATA = 1U << 1,
    // Applies only while guest code runs in the interpreter.
    DARWIN_OVERRIDE_INTERPRETER = 1U << 2,
} darwin_override_flags;

// Returns the address of the object `domain`'s process binds, or of the one resident images share when `domain` is
// nullptr.
typedef void *(*darwin_override_object)(darwin_domain *domain);

typedef struct {
    // The install name of the host library whose export this replaces.
    const char *library;
    // The symbol as Mach-O names it, with its leading underscore.
    const char *name;
    const void *address;
    darwin_override_flags flags;
} darwin_override;

#define DARWIN_CORE_FOUNDATION "/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation"
#define DARWIN_LIBOBJC "/usr/lib/libobjc.A.dylib"

// Makes guest imports of `name` that resolve in the host library `library` (its macOS install name) bind to `function`
// instead of the library's export: the guest side of interfaces whose host implementation must not see guest state
// directly.
#define DARWIN_OVERRIDE(library, name, function)                                                                       \
    __attribute__((used, section("__DATA_CONST,__darwin_ovrd"))) static const darwin_override                      \
        darwin_override_##function = {library, name, (const void *)function, 0};

// DARWIN_OVERRIDE for the data symbol `name`, bound to the object `object`.
#define DARWIN_OVERRIDE_DATA(library, name, object)                                                                    \
    __attribute__((used, section("__DATA_CONST,__darwin_ovrd"))) static const darwin_override                      \
        darwin_override_##object = {library, name, (const void *)object, DARWIN_OVERRIDE_DATA};

// DARWIN_OVERRIDE that applies only while guest code runs in the interpreter.
#define DARWIN_OVERRIDE_INTERPRETED(library, name, function)                                                           \
    __attribute__((used, section("__DATA_CONST,__darwin_ovrd"))) static const darwin_override                      \
        darwin_override_##function = {library, name, (const void *)function, DARWIN_OVERRIDE_INTERPRETER};

// Makes guest imports of the data symbol `name` from `library` bind to an object each process has its own copy of,
// whose address the darwin_override_object `function` returns.
#define DARWIN_OVERRIDE_PROCESS_OBJECT(library, name, function)                                                        \
    __attribute__((used, section("__DATA_CONST,__darwin_ovrd"))) static const darwin_override                      \
        darwin_override_##function = {library, name, (const void *)function, DARWIN_OVERRIDE_PROCESS};

// Resolves an override of `name` in the host library `library` for an image of `domain` (nullptr for a resident
// image).
bool darwin_override_resolve(darwin_domain *domain, const char *library, const char *name, uintptr_t *address);

// MARK: - Objective-C

// Releases the objects that container libraries keep for a process that exits.
void darwin_objc_process_exit(darwin_process *process);

// MARK: - Foundation

// The threads, run loops and operation queues of guest processes in Foundation (darwin_foundation_threads.m).
void darwin_foundation_global_init(void);
// Images of `domain` that were just bound and committed, before their initializers run.
void darwin_foundation_images_loaded(darwin_domain *domain, darwin_image *const *images, size_t count);
// Releases the Foundation state of a process that exits.
void darwin_foundation_process_exit(darwin_process *process);
// Translates a host path to the guest path the current process sees it at; paths the container does not show stay as
// they are.
void darwin_path_to_guest(const char *host, char guest[DARWIN_PATH_MAX]);

// MARK: - Built-in commands

// A run of a command the runtime implements itself (darwin_command.c). It runs on a host thread with the arguments,
// environment and descriptors of the process it stands for, and computes its output synchronously, which the
// runtime then delivers to the process.
typedef struct darwin_builtin_run darwin_builtin_run;

typedef struct {
    // Absolute guest path the command shows at, or "*" and a suffix that matches the paths ending in it, such as
    // "*/usr/bin/actool" for the tool of any Xcode. Paths inside the system image must also be listed in
    // darwin_builtins.def, which the image builder reads; others, such as a tool inside a mounted Xcode, need not.
    const char *path;
    // Returns the exit status; argv[0] is the last component of `path`.
    int (*main)(darwin_builtin_run *run, int argc, char **argv);
} darwin_builtin;

// Registers `function` as a built-in command at `path` in every container, from any translation unit.
#define DARWIN_BUILTIN(path, function)                                                                                 \
    __attribute__((used, section("__DATA_CONST,__darwin_builtin"))) static const darwin_builtin                        \
        darwin_builtin_##function = {path, function};

FILE *darwin_builtin_stdout(darwin_builtin_run *run);
FILE *darwin_builtin_stderr(darwin_builtin_run *run);
// The process's standard input; the run owns it.
int darwin_builtin_stdin(darwin_builtin_run *run);
const char *darwin_builtin_getenv(darwin_builtin_run *run, const char *name);
// The guest working directory of the process.
const char *darwin_builtin_directory(darwin_builtin_run *run);
darwin_container *darwin_builtin_container(darwin_builtin_run *run);
// The host path of the file at the guest `path` (relative paths start at the working directory), following symbolic
// links, which need not exist. Returns false with errno set.
bool darwin_builtin_host_path(darwin_builtin_run *run, const char *path, char host[PATH_MAX]);

// MARK: - Utility

__attribute__((format(printf, 2, 3))) void darwin_set_error(char **error_message, const char *format, ...);
void darwin_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
// Formats `address` as the guest image or host symbol containing it plus the offset.
void darwin_describe_address(uintptr_t address, char *buffer, size_t size);
// Logs the frames of every thread of every process.
void darwin_debug_dump_threads(void);
uint64_t darwin_monotonic_ns(void);

#endif
