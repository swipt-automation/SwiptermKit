#include "darwin_internal.h"
#include "../VMM/cpu/cpu_fast_layout.h"
#include "../VMM/cpu/cpu_flat.h"

#include <mach/mach.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

bool darwin_interpreting;

enum : size_t {
    INTERP_STACK_SIZE = 512 * 1024,
    SHADOW_SIZE = 64 * 1024,
    SHADOW_RECORD_WORDS = 4,
    THUNK_COUNT = 32768,
    THUNK_SLOTS = 2 * THUNK_COUNT,
    THUNK_SIZE = 8,
};

enum : uint32_t {
    ESR_EC_SHIFT = 26,
    EC_UNKNOWN = 0x00,
    EC_SVC = 0x15,
    EC_FETCH_ABORT = 0x20,
    EC_PC_ALIGNMENT = 0x22,
    EC_SP_ALIGNMENT = 0x26,
    EC_BRK = 0x3C,
    NZCV_MASK = 0xF0000000U,
};

typedef struct darwin_interp {
    vcpu_t *cpu;
    uintptr_t stack_top;
    void *stack;
    // Frame records for a host thread that runs guest code as no thread of a process.
    darwin_shadow fallback;
    // Runs interpreter code, between entering from native code and transferring back to it.
    _Atomic bool active;
    // Runs the flat core, whose faults are on guest memory.
    _Atomic bool running;
} darwin_interp;

static_assert(offsetof(darwin_interp, cpu) == 0 && offsetof(darwin_interp, stack_top) == 8);
static_assert(offsetof(vcpu_t, x) == 0 && offsetof(vcpu_t, sp_el) == CPU_SP && offsetof(vcpu_t, pc) == CPU_PC &&
              offsetof(vcpu_t, nzcv) == CPU_NZCV && offsetof(vcpu_t, v) == CPU_V);

uint64_t darwin_interp_key_slot;
uintptr_t darwin_thunk_targets[THUNK_COUNT];
extern const uint32_t darwin_thunks[];
void darwin_interp_return_frame(void);
void darwin_interp_enter(void);
[[noreturn]] void darwin_interp_launch(darwin_interp *interp);
[[noreturn]] void darwin_interp_transfer(vcpu_t *cpu, uintptr_t target, uintptr_t fp, uintptr_t lr);
[[noreturn]] void darwin_interp_call(uintptr_t sp, void (*function)(void *), void *argument, uintptr_t lr,
                                     uintptr_t fp);

static pthread_key_t interp_key;

static uintptr_t interp_return(void) {
    return (uintptr_t)darwin_interp_return_frame + 4;
}

// MARK: - Interpreter state

static void interp_free(void *raw) {
    darwin_interp *interp = raw;
    cpu_flat_destroy(interp->cpu);
    munmap(interp->stack, INTERP_STACK_SIZE);
    free(interp->fallback.base);
    free(interp);
}

darwin_interp *darwin_interp_current(void) {
    darwin_interp *interp = pthread_getspecific(interp_key);
    if (interp != nullptr) {
        return interp;
    }
    interp = calloc(1, sizeof(*interp));
    interp->cpu = cpu_flat_create();
    interp->stack = mmap(nullptr, INTERP_STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (interp->stack == MAP_FAILED) {
        darwin_log("darwin: interpreter: no memory for a stack\n");
        abort();
    }
    mprotect(interp->stack, DARWIN_PAGE_SIZE, PROT_NONE);
    interp->stack_top = (uintptr_t)interp->stack + INTERP_STACK_SIZE;
    pthread_setspecific(interp_key, interp);
    return interp;
}

// MARK: - Code

typedef struct {
    uintptr_t start;
    uintptr_t end;
    // Offsets from `start` of the functions the image starts, ascending.
    uint32_t *functions;
    uint32_t function_count;
} code_image;

static void thunk_global_blocks(const darwin_image *image);

static code_image *code_images;
static size_t code_image_count;
static pthread_rwlock_t code_lock = PTHREAD_RWLOCK_INITIALIZER;

static uint64_t read_uleb(const uint8_t **cursor, const uint8_t *end) {
    uint64_t value = 0;
    for (unsigned shift = 0; *cursor < end; shift += 7) {
        uint8_t byte = *(*cursor)++;
        value |= (uint64_t)(byte & 0x7F) << shift;
        if ((byte & 0x80) == 0) {
            break;
        }
    }
    return value;
}

void darwin_interp_image_added(darwin_image *image) {
    if (!darwin_interpreting) {
        return;
    }
    const struct mach_header_64 *header = image->header;
    const uint8_t *cursor = (const uint8_t *)(header + 1);
    const struct linkedit_data_command *starts = nullptr;
    uint64_t text = image->vm_base;
    for (uint32_t index = 0; index < header->ncmds; ++index) {
        const struct load_command *command = (const void *)cursor;
        if (command->cmd == LC_FUNCTION_STARTS) {
            starts = (const void *)command;
        } else if (command->cmd == LC_SEGMENT_64 &&
                   strcmp(((const struct segment_command_64 *)command)->segname, SEG_TEXT) == 0) {
            text = ((const struct segment_command_64 *)command)->vmaddr;
        }
        cursor += command->cmdsize;
    }
    code_image entry = {.start = image->base, .end = image->base + image->size};
    if (starts != nullptr) {
        const uint8_t *data = image->slice + starts->dataoff;
        const uint8_t *end = data + starts->datasize;
        size_t capacity = 64;
        entry.functions = malloc(capacity * sizeof(uint32_t));
        uint64_t offset = text - image->vm_base;
        while (data < end) {
            uint64_t delta = read_uleb(&data, end);
            if (delta == 0) {
                break;
            }
            offset += delta;
            if (entry.function_count == capacity) {
                capacity *= 2;
                entry.functions = realloc(entry.functions, capacity * sizeof(uint32_t));
            }
            entry.functions[entry.function_count++] = (uint32_t)offset;
        }
    }
    pthread_rwlock_wrlock(&code_lock);
    size_t position = 0;
    while (position < code_image_count && code_images[position].start < entry.start) {
        position++;
    }
    code_images = realloc(code_images, (code_image_count + 1) * sizeof(*code_images));
    memmove(&code_images[position + 1], &code_images[position], (code_image_count - position) * sizeof(*code_images));
    code_images[position] = entry;
    code_image_count++;
    pthread_rwlock_unlock(&code_lock);
    thunk_global_blocks(image);
}

static bool function_start(uintptr_t address) {
    bool found = false;
    pthread_rwlock_rdlock(&code_lock);
    size_t low = 0, high = code_image_count;
    while (low < high) {
        size_t middle = (low + high) / 2;
        if (code_images[middle].end <= address) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    if (low < code_image_count && code_images[low].start <= address) {
        const code_image *image = &code_images[low];
        uint32_t offset = (uint32_t)(address - image->start);
        uint32_t first = 0, last = image->function_count;
        while (first < last) {
            uint32_t middle = (first + last) / 2;
            if (image->functions[middle] < offset) {
                first = middle + 1;
            } else {
                last = middle;
            }
        }
        found = first < image->function_count && image->functions[first] == offset;
    }
    pthread_rwlock_unlock(&code_lock);
    return found;
}

static void code_images_remove(uintptr_t address, size_t size) {
    pthread_rwlock_wrlock(&code_lock);
    for (size_t index = 0; index < code_image_count;) {
        if (code_images[index].start >= address && code_images[index].end <= address + size) {
            free(code_images[index].functions);
            memmove(&code_images[index], &code_images[index + 1],
                    (code_image_count - index - 1) * sizeof(*code_images));
            code_image_count--;
        } else {
            index++;
        }
    }
    pthread_rwlock_unlock(&code_lock);
}

bool cpu_flat_code(uint64_t va_page) {
    return darwin_exec_code((uintptr_t)va_page);
}

// MARK: - Thunks

static struct {
    os_unfair_lock lock;
    uint32_t used;
    uint32_t free_head;
    // Open addressing from guest address to thunk index + 1; UINT32_MAX marks a removed entry.
    uint32_t slots[THUNK_SLOTS];
    uint32_t next_free[THUNK_COUNT];
} thunks = {.lock = OS_UNFAIR_LOCK_INIT, .free_head = UINT32_MAX};

static uint32_t thunk_hash(uintptr_t guest) {
    return (uint32_t)((guest >> 2) * 0x9E3779B97F4A7C15ULL >> 40) & (THUNK_SLOTS - 1);
}

static uintptr_t thunk_address(uint32_t index) {
    return (uintptr_t)darwin_thunks + (uintptr_t)index * THUNK_SIZE;
}

static uintptr_t thunk_for(uintptr_t guest) {
    os_unfair_lock_lock(&thunks.lock);
    uint32_t slot = thunk_hash(guest);
    uint32_t vacant = UINT32_MAX;
    for (;; slot = (slot + 1) & (THUNK_SLOTS - 1)) {
        uint32_t entry = thunks.slots[slot];
        if (entry == 0) {
            break;
        }
        if (entry == UINT32_MAX) {
            vacant = vacant == UINT32_MAX ? slot : vacant;
            continue;
        }
        if (darwin_thunk_targets[entry - 1] == guest) {
            os_unfair_lock_unlock(&thunks.lock);
            return thunk_address(entry - 1);
        }
    }
    uint32_t index;
    if (thunks.free_head != UINT32_MAX) {
        index = thunks.free_head;
        thunks.free_head = thunks.next_free[index];
    } else if (thunks.used < THUNK_COUNT) {
        index = thunks.used++;
    } else {
        os_unfair_lock_unlock(&thunks.lock);
        return guest;
    }
    darwin_thunk_targets[index] = guest;
    thunks.slots[vacant != UINT32_MAX ? vacant : slot] = index + 1;
    os_unfair_lock_unlock(&thunks.lock);
    return thunk_address(index);
}

static uintptr_t thunk_guest(uintptr_t address) {
    uintptr_t offset = address - (uintptr_t)darwin_thunks;
    if (offset >= THUNK_COUNT * THUNK_SIZE || offset % THUNK_SIZE != 0) {
        return 0;
    }
    return darwin_thunk_targets[offset / THUNK_SIZE];
}

void *darwin_guest_function(const void *function) {
    if (!darwin_interpreting || !darwin_exec_code((uintptr_t)function) || ((uintptr_t)function & 3) != 0) {
        return (void *)function;
    }
    return (void *)thunk_for((uintptr_t)function);
}

uintptr_t darwin_guest_address(uintptr_t address) {
    uintptr_t guest = darwin_interpreting ? thunk_guest(address) : 0;
    return guest != 0 ? guest : address;
}

void darwin_interp_invalidate(uintptr_t address, size_t size) {
    if (darwin_interpreting) {
        cpu_flat_invalidate(address, size);
    }
}

void darwin_interp_release(uintptr_t address, size_t size) {
    if (!darwin_interpreting) {
        return;
    }
    cpu_flat_invalidate(address, size);
    code_images_remove(address, size);
    os_unfair_lock_lock(&thunks.lock);
    for (uint32_t slot = 0; slot < THUNK_SLOTS; ++slot) {
        uint32_t entry = thunks.slots[slot];
        if (entry == 0 || entry == UINT32_MAX || darwin_thunk_targets[entry - 1] - address >= size) {
            continue;
        }
        thunks.slots[slot] = UINT32_MAX;
        darwin_thunk_targets[entry - 1] = 0;
        thunks.next_free[entry - 1] = thunks.free_head;
        thunks.free_head = entry - 1;
    }
    os_unfair_lock_unlock(&thunks.lock);
}

typedef struct {
    void *isa;
    int flags;
    int reserved;
    uintptr_t invoke;
} block_header;

extern void *_NSConcreteStackBlock[];
extern void *_NSConcreteMallocBlock[];
extern void *_NSConcreteGlobalBlock[];

// Native code calls a block through its invoke pointer with the block in x0: once native code calls the guest invoke
// function of a heap, global or stack block, the block calls it through a thunk instead of faulting again. This runs
// in the fault handler, so the kernel reads and writes the block, which fails on memory that is not a writable block
// rather than faulting.
static void thunk_block(uintptr_t block, uintptr_t invoke) {
    block_header header;
    vm_size_t size = 0;
    if ((block & 7) != 0 ||
        vm_read_overwrite(mach_task_self(), block, sizeof(header), (vm_address_t)&header, &size) != KERN_SUCCESS ||
        size != sizeof(header) || header.invoke != invoke ||
        (header.isa != _NSConcreteMallocBlock && header.isa != _NSConcreteGlobalBlock &&
         header.isa != _NSConcreteStackBlock)) {
        return;
    }
    uintptr_t thunk = thunk_for(invoke);
    if (thunk != invoke) {
        vm_write(mach_task_self(), block + offsetof(block_header, invoke), (vm_offset_t)&thunk, sizeof(thunk));
    }
}

enum : int {
    BLOCK_IS_GLOBAL = 1 << 28,
};

// Native code may load the invoke pointer of a global block once and call it many times (qsort_b), so the global blocks
// of an image call their guest invoke functions through thunks from the start.
static void thunk_global_blocks(const darwin_image *image) {
    for (uint32_t index = 0; index < image->segment_count; ++index) {
        const darwin_segment *segment = &image->segments[index];
        if ((segment->initprot & VM_PROT_WRITE) == 0 || segment->filesize < sizeof(block_header)) {
            continue;
        }
        uintptr_t *word = (uintptr_t *)(image->base + (segment->vmaddr - image->vm_base));
        uintptr_t *end = word + segment->filesize / sizeof(*word) - sizeof(block_header) / sizeof(*word) + 1;
        for (; word < end; ++word) {
            if (*word != (uintptr_t)_NSConcreteGlobalBlock) {
                continue;
            }
            block_header *block = (block_header *)word;
            if ((block->flags & BLOCK_IS_GLOBAL) != 0 && (block->invoke & 3) == 0 && darwin_exec_code(block->invoke)) {
                block->invoke = thunk_for(block->invoke);
            }
        }
    }
}

// Guest function pointers and stack blocks that guest code passes to native code reach the interpreter through thunks
// rather than by faulting when native code calls them.
static void convert_arguments(vcpu_t *cpu) {
    darwin_thread *thread = darwin_thread_current();
    uintptr_t stack_low = thread != nullptr ? thread->stack_top - thread->stack_size : 0;
    uintptr_t stack_top = thread != nullptr ? thread->stack_top : 0;
    for (int index = 0; index < 8; ++index) {
        uintptr_t value = cpu->x[index];
        if ((value & 3) != 0) {
            continue;
        }
        if (darwin_exec_code(value)) {
            if (function_start(value)) {
                cpu->x[index] = thunk_for(value);
            }
        } else if (value - stack_low < stack_top - stack_low && (value & 7) == 0) {
            block_header *block = (void *)value;
            if (value + sizeof(*block) <= stack_top && block->isa == _NSConcreteStackBlock &&
                darwin_exec_code(block->invoke)) {
                block->invoke = thunk_for(block->invoke);
            }
        }
    }
}

void darwin_interp_classes_added(darwin_image *image) {
    if (!darwin_interpreting) {
        return;
    }
    unsigned int count = 0;
    const char **names = objc_copyClassNamesForImage(image->host_path, &count);
    for (unsigned int index = 0; index < count; ++index) {
        Class cls = objc_getClass(names[index]);
        for (int meta = 0; cls != Nil && meta < 2; ++meta, cls = object_getClass((id)cls)) {
            unsigned int method_count = 0;
            Method *methods = class_copyMethodList(cls, &method_count);
            for (unsigned int method = 0; method < method_count; ++method) {
                IMP implementation = method_getImplementation(methods[method]);
                if (darwin_exec_code((uintptr_t)implementation)) {
                    method_setImplementation(methods[method], (IMP)thunk_for((uintptr_t)implementation));
                }
            }
            free(methods);
        }
    }
    free(names);
}

// MARK: - Shadow frames

static darwin_shadow *shadow_of(darwin_interp *interp) {
    darwin_thread *thread = darwin_thread_current();
    if (thread != nullptr && thread->process != nullptr && thread->process->domain != nullptr) {
        if (thread->shadow.base == nullptr) {
            uintptr_t *base = darwin_pages_alloc(thread->process->domain, SHADOW_SIZE);
            if (base == nullptr) {
                darwin_log("darwin: interpreter: no memory for frame records\n");
                abort();
            }
            thread->shadow = (darwin_shadow){.base = base, .top = base, .limit = base + SHADOW_SIZE / sizeof(*base)};
        }
        return &thread->shadow;
    }
    if (interp->fallback.base == nullptr) {
        uintptr_t *base = malloc(SHADOW_SIZE);
        interp->fallback = (darwin_shadow){.base = base, .top = base, .limit = base + SHADOW_SIZE / sizeof(*base)};
    }
    return &interp->fallback;
}

static bool shadow_holds(const darwin_shadow *shadow, uintptr_t frame) {
    return shadow->base != nullptr && frame >= (uintptr_t)shadow->base && frame < (uintptr_t)shadow->limit;
}

static uintptr_t *shadow_push(darwin_interp *interp, const vcpu_t *cpu) {
    darwin_shadow *shadow = shadow_of(interp);
    if (shadow->top + SHADOW_RECORD_WORDS > shadow->limit) {
        darwin_log("darwin: interpreter: native calls nest too deeply\n");
        abort();
    }
    uintptr_t *record = shadow->top;
    record[0] = cpu->x[29];
    record[1] = cpu->x[30];
    record[2] = cpu->sp_el[0];
    record[3] = 0;
    shadow->top = record + SHADOW_RECORD_WORDS;
    return record;
}

// Drops the records of the calls that an unwinder or longjmp left for guest code at `sp` with frame pointer `fp`: those
// made from frames below `sp`, and one made from the frame at `sp` itself, as C++ code makes the call that throws an
// exception it catches. Only code that a native call tail-called runs at the stack pointer of the call while the call
// is outstanding, and such code has made no frame of its own yet, so `fp` is still the call's record.
static void shadow_unwind(darwin_interp *interp, uintptr_t sp, uintptr_t fp) {
    darwin_shadow *shadow = shadow_of(interp);
    while (shadow->top > shadow->base) {
        uintptr_t *record = shadow->top - SHADOW_RECORD_WORDS;
        if (record[2] > sp || (record[2] == sp && (uintptr_t)record == fp)) {
            break;
        }
        shadow->top = record;
    }
}

bool darwin_interp_thread_shadow_frame(const darwin_thread *thread, uintptr_t frame) {
    return darwin_interpreting && shadow_holds(&thread->shadow, frame);
}

bool darwin_interp_shadow_frame(uintptr_t frame) {
    if (!darwin_interpreting) {
        return false;
    }
    darwin_thread *thread = darwin_thread_current();
    darwin_interp *interp = pthread_getspecific(interp_key);
    return (thread != nullptr && shadow_holds(&thread->shadow, frame)) ||
           (interp != nullptr && shadow_holds(&interp->fallback, frame));
}

bool darwin_interp_return_address(uintptr_t address) {
    return darwin_interpreting && address == interp_return();
}

void darwin_interp_thread_exit(darwin_thread *thread) {
    if (thread->shadow.base != nullptr) {
        darwin_pages_free(thread->process->domain, thread->shadow.base, SHADOW_SIZE);
        thread->shadow = (darwin_shadow){0};
    }
}

// MARK: - Running

static void state_from_cpu(const vcpu_t *cpu, darwin_async_frame *frame) {
    memcpy(frame->thread_state.__x, cpu->x, sizeof(frame->thread_state.__x));
    frame->thread_state.__fp = cpu->x[29];
    frame->thread_state.__lr = cpu->x[30];
    frame->thread_state.__sp = cpu->sp_el[0];
    frame->thread_state.__pc = cpu->pc;
    frame->thread_state.__cpsr = cpu->nzcv & NZCV_MASK;
    memcpy(frame->neon_state.__v, cpu->v, sizeof(frame->neon_state.__v));
    uint64_t value;
    __asm__ volatile("mrs %0, fpsr" : "=r"(value));
    frame->neon_state.__fpsr = (uint32_t)value;
    __asm__ volatile("mrs %0, fpcr" : "=r"(value));
    frame->neon_state.__fpcr = (uint32_t)value;
}

static void state_to_cpu(const darwin_async_frame *frame, vcpu_t *cpu) {
    memcpy(cpu->x, frame->thread_state.__x, sizeof(frame->thread_state.__x));
    cpu->x[29] = frame->thread_state.__fp;
    cpu->x[30] = frame->thread_state.__lr;
    cpu->sp_el[0] = frame->thread_state.__sp;
    cpu->pc = frame->thread_state.__pc;
    cpu->nzcv = frame->thread_state.__cpsr & NZCV_MASK;
    memcpy(cpu->v, frame->neon_state.__v, sizeof(cpu->v));
    __asm__ volatile("msr fpsr, %0" : : "r"((uint64_t)frame->neon_state.__fpsr));
    __asm__ volatile("msr fpcr, %0" : : "r"((uint64_t)frame->neon_state.__fpcr));
}

// Native code continues at `target` with the guest state. A call from guest code returns through
// interp_return(), which a frame record of the call leads back to the guest.
[[noreturn]] static void transfer(darwin_interp *interp, uintptr_t target) {
    vcpu_t *cpu = interp->cpu;
    uintptr_t fp = cpu->x[29];
    uintptr_t lr = cpu->x[30];
    if (darwin_exec_code(lr)) {
        fp = (uintptr_t)shadow_push(interp, cpu);
        lr = interp_return();
    }
    convert_arguments(cpu);
    atomic_store_explicit(&interp->active, false, memory_order_relaxed);
    darwin_interp_transfer(cpu, target, fp, lr);
}

static void jmp_save(vcpu_t *cpu, int save) {
    uint64_t *buffer = (uint64_t *)cpu->x[0];
    memcpy(buffer, &cpu->x[19], 10 * sizeof(uint64_t));
    buffer[10] = cpu->x[29];
    buffer[11] = cpu->x[30];
    buffer[12] = cpu->sp_el[0];
    for (int index = 0; index < 8; ++index) {
        memcpy(&buffer[13 + index], &cpu->v[8 + index], sizeof(uint64_t));
    }
    cpu->x[0] = (uint64_t)darwin_jmp_save(buffer, save);
    cpu->pc = cpu->x[30];
}

static void jmp_restore(darwin_interp *interp) {
    vcpu_t *cpu = interp->cpu;
    const uint64_t *buffer = (const uint64_t *)cpu->x[0];
    int value = (int)cpu->x[1];
    darwin_jmp_restore((void *)buffer);
    memcpy(&cpu->x[19], buffer, 10 * sizeof(uint64_t));
    cpu->x[29] = buffer[10];
    cpu->x[30] = buffer[11];
    cpu->sp_el[0] = buffer[12];
    for (int index = 0; index < 8; ++index) {
        memset(&cpu->v[8 + index], 0, sizeof(cpu->v[0]));
        memcpy(&cpu->v[8 + index], &buffer[13 + index], sizeof(uint64_t));
    }
    cpu->x[0] = (uint64_t)(value != 0 ? value : 1);
    cpu->pc = cpu->x[30];
    shadow_unwind(interp, cpu->sp_el[0], cpu->x[29]);
}

typedef struct {
    int signal;
    uintptr_t address;
    uintptr_t pc;
    uintptr_t lr;
    uintptr_t fp;
} trap_report;

static void trap_on_host_stack(void *argument) {
    const trap_report *report = argument;
    darwin_guest_fault(report->signal, report->address, report->pc, report->lr, report->fp);
}

// Reports a fault of the guest code at `pc` as the fault handler does for guest code running natively.
[[noreturn]] static void trap(darwin_interp *interp, int signal, uintptr_t address, uintptr_t pc) {
    vcpu_t *cpu = interp->cpu;
    trap_report report = {.signal = signal, .address = address, .pc = pc, .lr = cpu->x[30], .fp = cpu->x[29]};
    darwin_thread *thread = darwin_thread_current();
    if (thread == nullptr || thread->host_stack_top == 0 || thread->process->domain == nullptr) {
        darwin_log("darwin: interpreter: %s at pc %p on a thread of no process\n", strsignal(signal), (void *)pc);
        abort();
    }
    atomic_store_explicit(&interp->active, false, memory_order_relaxed);
    darwin_call_on_host_stack(trap_on_host_stack, &report);
    __builtin_unreachable();
}

[[noreturn]] static void exception(darwin_interp *interp) {
    vcpu_t *cpu = interp->cpu;
    uint32_t ec = cpu->exit.esr >> ESR_EC_SHIFT;
    int signal = ec == EC_BRK                                     ? SIGTRAP
                 : ec == EC_SVC                                   ? SIGSYS
                 : ec == EC_PC_ALIGNMENT || ec == EC_SP_ALIGNMENT ? SIGBUS
                                                                  : SIGILL;
    trap(interp, signal, ec == EC_PC_ALIGNMENT ? cpu->exit.far : cpu->pc, cpu->pc);
}

// Execution left guest code for `cpu->pc`: a thunk leads back into it, runtime functions that work on the guest
// registers run here, and anything else is native code.
static void leave(darwin_interp *interp) {
    vcpu_t *cpu = interp->cpu;
    uintptr_t target = cpu->pc;
    uintptr_t guest = thunk_guest(target);
    if (guest != 0) {
        cpu->pc = guest;
    } else if (target == (uintptr_t)darwin_tlv_get_addr) {
        cpu->x[0] = (uint64_t)darwin_tlv_address((void *)cpu->x[0], cpu->x[30]);
        cpu->pc = cpu->x[30];
    } else if (target == (uintptr_t)darwin_setjmp) {
        jmp_save(cpu, 1);
    } else if (target == (uintptr_t)darwin__setjmp) {
        jmp_save(cpu, 0);
    } else if (target == (uintptr_t)darwin_sigsetjmp) {
        jmp_save(cpu, (int)cpu->x[1]);
    } else if (target == (uintptr_t)darwin_longjmp) {
        jmp_restore(interp);
    } else if (darwin_missing_symbol_range(target)) {
        trap(interp, SIGBUS, target, target);
    } else {
        transfer(interp, target);
    }
}

// Handles the requests of the runtime signal handler, as it does for guest code running natively.
static void safepoint(darwin_interp *interp) {
    vcpu_t *cpu = interp->cpu;
    atomic_store_explicit(&cpu->stop_requested, false, memory_order_relaxed);
    darwin_thread *thread = darwin_thread_current();
    if (thread == nullptr || thread->process == nullptr || thread->process->domain == nullptr) {
        return;
    }
    darwin_domain *domain = thread->process->domain;
    pthread_mutex_lock(&domain->lock);
    bool doomed = darwin_thread_doomed_locked(thread);
    bool held = darwin_thread_held_locked(thread);
    pthread_mutex_unlock(&domain->lock);
    if (doomed) {
        atomic_store_explicit(&interp->active, false, memory_order_relaxed);
        darwin_thread_exit();
    }
    if (held) {
        darwin_run_release(thread);
        if (!darwin_run_acquire(thread)) {
            atomic_store_explicit(&interp->active, false, memory_order_relaxed);
            darwin_thread_exit();
        }
    }
    if (darwin_signals_deliverable(thread) != 0) {
        uintptr_t address = (cpu->sp_el[0] - DARWIN_RED_ZONE - sizeof(darwin_async_frame)) & ~(uintptr_t)15;
        darwin_async_frame *frame = (darwin_async_frame *)address;
        state_from_cpu(cpu, frame);
        atomic_store(&thread->interrupted, &frame->thread_state);
        atomic_store_explicit(&interp->active, false, memory_order_relaxed);
        darwin_interp_call(address, (void (*)(void *))darwin_async_entry, frame, cpu->pc, cpu->x[29]);
    }
}

[[noreturn]] void darwin_interp_run(darwin_interp *interp) {
    vcpu_t *cpu = interp->cpu;
    atomic_store_explicit(&interp->active, true, memory_order_relaxed);
    darwin_thread *thread = darwin_thread_current();
    if (thread != nullptr) {
        thread->interp = interp;
    }
    for (;;) {
        atomic_store_explicit(&interp->running, true, memory_order_relaxed);
        atomic_signal_fence(memory_order_seq_cst);
        cpu_flat_run(cpu);
        atomic_signal_fence(memory_order_seq_cst);
        atomic_store_explicit(&interp->running, false, memory_order_relaxed);
        if (cpu->exit.kind == VCPU_EXIT_NONE) {
            safepoint(interp);
        } else if (cpu->exit.esr >> ESR_EC_SHIFT == EC_FETCH_ABORT) {
            leave(interp);
        } else {
            exception(interp);
        }
    }
}

[[noreturn]] void darwin_interp_returned(darwin_interp *interp, uintptr_t *record) {
    darwin_thread *thread = darwin_thread_current();
    darwin_shadow *shadow = thread != nullptr && shadow_holds(&thread->shadow, (uintptr_t)record) ? &thread->shadow
                                                                                                  : &interp->fallback;
    shadow->top = record;
    darwin_interp_run(interp);
}

// Entered on the guest stack with the guest registers of a host call or return into guest code, or of guest code
// that a delivered signal interrupted.
[[noreturn]] static void frame_entry(darwin_async_frame *frame) {
    darwin_interp *interp = darwin_interp_current();
    state_to_cpu(frame, interp->cpu);
    if (!function_start(frame->thread_state.__pc)) {
        shadow_unwind(interp, frame->thread_state.__sp, frame->thread_state.__fp);
    }
    darwin_interp_launch(interp);
}

// How far below the interrupted stack pointer a handler on the same stack runs.
#define REDIRECT_STACK_REACH ((uintptr_t)1 << 20)

void darwin_interp_redirect(ucontext_t *context) {
    struct __darwin_arm_thread_state64 *state = &context->uc_mcontext->__ss;
    uintptr_t address = (state->__sp - DARWIN_RED_ZONE - sizeof(darwin_async_frame)) & ~(uintptr_t)15;
    // A handler that runs on the stack of the code it interrupted, as on a host thread with no signal stack, lies below
    // it with the signal frame, which the frame must not overwrite before sigreturn reads it.
    uintptr_t handler = (uintptr_t)__builtin_frame_address(0);
    if (handler < state->__sp && address < state->__sp && handler + REDIRECT_STACK_REACH > state->__sp) {
        address = (handler - DARWIN_RED_ZONE - sizeof(darwin_async_frame)) & ~(uintptr_t)15;
    }
    darwin_async_frame *frame = (darwin_async_frame *)address;
    frame->thread_state = *state;
    frame->neon_state = context->uc_mcontext->__ns;
    state->__x[0] = address;
    state->__lr = state->__pc;
    state->__sp = address;
    state->__pc = (uint64_t)(uintptr_t)frame_entry;
}

bool darwin_interp_fault(int signal, siginfo_t *info, ucontext_t *context, darwin_thread *thread) {
    if (!darwin_interpreting) {
        return false;
    }
    struct __darwin_arm_thread_state64 *state = &context->uc_mcontext->__ss;
    uintptr_t pc = (uintptr_t)state->__pc;
    if ((signal == SIGBUS || signal == SIGSEGV) && (uintptr_t)info->si_addr == pc && (pc & 3) == 0 &&
        darwin_exec_code(pc)) {
        thunk_block((uintptr_t)state->__x[0], pc);
        darwin_interp_redirect(context);
        return true;
    }
    darwin_interp *interp = pthread_getspecific(interp_key);
    if (interp == nullptr || !atomic_load_explicit(&interp->active, memory_order_relaxed) || thread == nullptr ||
        thread->host_stack_top == 0 || thread->process->domain == nullptr) {
        return false;
    }
    vcpu_t *cpu = interp->cpu;
    uint64_t guest_pc = atomic_load_explicit(&interp->running, memory_order_relaxed)
                            ? cpu_flat_fault_pc(cpu, pc, state->__x)
                            : 0;
    atomic_store_explicit(&interp->active, false, memory_order_relaxed);
    state->__x[0] = (uint64_t)signal;
    state->__x[1] = (uint64_t)(uintptr_t)info->si_addr;
    state->__x[2] = guest_pc != 0 ? guest_pc : cpu->pc;
    state->__x[3] = cpu->x[30];
    state->__x[4] = cpu->x[29];
    state->__sp = thread->host_stack_top;
    state->__fp = 0;
    state->__lr = 0;
    state->__pc = (uint64_t)(uintptr_t)darwin_guest_fault;
    return true;
}

bool darwin_interp_interrupt(darwin_thread *thread) {
    darwin_interp *interp = darwin_interpreting ? thread->interp : nullptr;
    if (interp == nullptr || !atomic_load_explicit(&interp->active, memory_order_relaxed)) {
        return false;
    }
    atomic_store_explicit(&interp->cpu->stop_requested, true, memory_order_release);
    return true;
}

bool darwin_interp_thread_state(darwin_thread *thread, const struct __darwin_arm_thread_state64 *host,
                                struct __darwin_arm_thread_state64 *registers) {
    darwin_interp *interp = thread->interp;
    if (!darwin_interpreting || interp == nullptr || !atomic_load_explicit(&interp->active, memory_order_relaxed)) {
        return false;
    }
    const vcpu_t *cpu = interp->cpu;
    struct __darwin_arm_thread_state64 native = *host;
    uint64_t pc = atomic_load_explicit(&interp->running, memory_order_relaxed)
                      ? cpu_flat_fault_pc(cpu, (uintptr_t)native.__pc, native.__x)
                      : 0;
    *registers = native;
    memcpy(registers->__x, cpu->x, sizeof(registers->__x));
    registers->__fp = cpu->x[29];
    registers->__lr = cpu->x[30];
    registers->__sp = cpu->sp_el[0];
    registers->__pc = pc != 0 ? pc : cpu->pc;
    return true;
}

// MARK: - Objective-C

// The return value handshake of objc_autoreleaseReturnValue and objc_retainAutoreleasedReturnValue matches return
// addresses, which are the same for every native call of interpreted code.
void *objc_autorelease(void *object);
void *objc_retain(void *object);
void *objc_retainAutorelease(void *object);

static void *interp_autorelease_return(void *object) {
    return objc_autorelease(object);
}

static void *interp_retain_autoreleased(void *object) {
    return objc_retain(object);
}

static void *interp_claim_autoreleased(void *object) {
    return objc_retain(object);
}

static void *interp_unsafe_claim_autoreleased(void *object) {
    return object;
}

static void *interp_retain_autorelease_return(void *object) {
    return objc_retainAutorelease(object);
}

DARWIN_OVERRIDE_INTERPRETED(DARWIN_LIBOBJC, "_objc_autoreleaseReturnValue", interp_autorelease_return)
DARWIN_OVERRIDE_INTERPRETED(DARWIN_LIBOBJC, "_objc_retainAutoreleasedReturnValue", interp_retain_autoreleased)
DARWIN_OVERRIDE_INTERPRETED(DARWIN_LIBOBJC, "_objc_claimAutoreleasedReturnValue", interp_claim_autoreleased)
DARWIN_OVERRIDE_INTERPRETED(DARWIN_LIBOBJC, "_objc_unsafeClaimAutoreleasedReturnValue", interp_unsafe_claim_autoreleased)
DARWIN_OVERRIDE_INTERPRETED(DARWIN_LIBOBJC, "_objc_retainAutoreleaseReturnValue", interp_retain_autorelease_return)

// MARK: - Initialization

void darwin_interp_global_init(void) {
    pthread_key_create(&interp_key, interp_free);
    darwin_interp_key_slot = interp_key;
}
