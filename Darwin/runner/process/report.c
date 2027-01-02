// Tells the host about a crash of the program, for a report like those of ReportCrash. The program may have crashed
// with any lock held, so nothing here allocates memory from its heap or takes a lock of the loader.
#include "runner/loader/image.h"
#include "runner/loader/symbols.h"
#include "runner/process/process.h"
#include "runner/runtime.h"
#include "shared/crash.h"
#include "shared/gate.h"
#include "shared/ipc.h"

#include <dlfcn.h>
#include <mach-o/dyld_images.h>
#include <mach-o/getsect.h>
#include <mach/mach.h>
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

extern const void *_dyld_get_shared_cache_range(size_t *length);
extern bool _dyld_get_shared_cache_uuid(uuid_t uuid);

enum : size_t {
    REPORT_SIZE = 4 << 20,
    MAX_THREADS = 256,
    MAX_FRAMES = 256,
    MAX_IMAGES = 256,
    MAX_SECTIONS = 256,
};

typedef struct {
    const struct mach_header_64 *header;
    const char *path;
    // NULL for one of the host.
    const darwin_image *guest;
    uint64_t base;
    uint64_t size;
} loaded_image;

typedef struct {
    size_t image_count;
    loaded_image images[MAX_IMAGES];
    // Those of the image whose symbols are read.
    struct section_64 sections[MAX_SECTIONS];
    const struct dyld_all_image_infos *host;
    // Whether dyld may hold its lock.
    bool in_dyld;
    crash_header header;
    size_t size;
    uint8_t data[];
} report;

static void append(report *report, const void *data, size_t size) {
    if (size <= REPORT_SIZE - sizeof(*report) - report->size) {
        memcpy(report->data + report->size, data, size);
        report->size += size;
    }
}

static bool copy_memory(uint64_t address, void *out, size_t size) {
    vm_size_t copied;
    return vm_read_overwrite(mach_task_self(), (vm_address_t)address, size, (vm_address_t)out, &copied) ==
               KERN_SUCCESS &&
           copied == size;
}

// Returns the length of what fits and can be read, which it ends with a zero.
static size_t copy_string(uint64_t address, char *out, size_t size) {
    size_t length = 0;
    while (address && length < size - 1) {
        size_t part = MIN(size - 1 - length, DARWIN_PAGE_SIZE - (address + length) % DARWIN_PAGE_SIZE);
        if (!copy_memory(address + length, out + length, part)) {
            break;
        }
        size_t found = strnlen(out + length, part);
        length += found;
        if (found < part) {
            break;
        }
    }
    out[length] = '\0';
    return length;
}

static void append_string(report *report, uint64_t address) {
    char text[DARWIN_PATH_MAX];
    append(report, text, copy_string(address, text, sizeof(text)) + 1);
}

static uint64_t strip(uint64_t address) {
    register uint64_t pointer __asm__("x30") = address;
    __asm__("hint #7" : "+r"(pointer));
    return pointer;
}

// MARK: - Images

static const struct load_command *find_command(const struct mach_header_64 *header, uint32_t kind, const char *name) {
    const struct load_command *command = (const void *)(header + 1);
    for (uint32_t i = 0; i < header->ncmds; ++i) {
        if (command->cmd == kind && (!name || !strcmp(((const struct segment_command_64 *)command)->segname, name))) {
            return command;
        }
        command = (const void *)((const uint8_t *)command + command->cmdsize);
    }
    return nullptr;
}

// The program may have overwritten what the loader knows about its images. Returns no header for one that is not there.
static loaded_image guest_image(size_t index) {
    const darwin_image *address;
    darwin_image image;
    struct mach_header_64 header;
    if (!copy_memory((uint64_t)&darwin_images.items[index], &address, sizeof(address)) ||
        !copy_memory((uint64_t)address, &image, sizeof(image)) || !copy_memory(image.base, &header, sizeof(header)) ||
        header.magic != MH_MAGIC_64) {
        return (loaded_image){};
    }
    return (loaded_image){
        .header = (const struct mach_header_64 *)image.base,
        .path = image.real_path ?: image.path,
        .guest = address,
        .base = image.base,
        .size = image.size,
    };
}

static loaded_image host_image(const struct mach_header *header, const char *path) {
    const struct segment_command_64 *text = (const void *)find_command((const void *)header, LC_SEGMENT_64, "__TEXT");
    return (loaded_image){
        .header = (const void *)header,
        .path = path,
        .base = (uint64_t)header,
        .size = text ? text->vmsize : 0,
    };
}

static void each_image(const report *report, bool (^body)(const loaded_image *image)) {
    for (size_t i = 0; i < darwin_images_published; ++i) {
        loaded_image image = guest_image(i);
        if (image.header && !body(&image)) {
            return;
        }
    }
    const struct dyld_all_image_infos *infos = report->host;
    if (!infos) {
        return;
    }
    loaded_image dyld = host_image(infos->dyldImageLoadAddress, "/usr/lib/dyld");
    if (!body(&dyld)) {
        return;
    }
    for (uint32_t i = 0; infos->infoArray && i < infos->infoArrayCount; ++i) {
        loaded_image image = host_image(infos->infoArray[i].imageLoadAddress, infos->infoArray[i].imageFilePath);
        if (!body(&image)) {
            return;
        }
    }
}

// Returns the image that contains the address, which the report then lists.
static const loaded_image *image_of(report *report, uint64_t address) {
    for (size_t i = 0; i < report->image_count; ++i) {
        if (address - report->images[i].base < report->images[i].size) {
            return &report->images[i];
        }
    }
    if (report->image_count == MAX_IMAGES) {
        return nullptr;
    }
    __block bool found = false;
    loaded_image *next = &report->images[report->image_count];
    each_image(report, ^bool(const loaded_image *image) {
        found = address - image->base < image->size;
        if (found) {
            *next = *image;
        }
        return !found;
    });
    report->image_count += found;
    return found ? next : nullptr;
}

static uint64_t symbol_of(report *report, uint64_t address, const char **name) {
    const loaded_image *image = image_of(report, address);
    uintptr_t start = 0;
    *name = nullptr;
    if (image && image->guest) {
        darwin_image guest;
        if (copy_memory((uint64_t)image->guest, &guest, sizeof(guest)) && guest.section_count <= MAX_SECTIONS &&
            copy_memory((uint64_t)guest.sections, report->sections, guest.section_count * sizeof(*guest.sections))) {
            guest.sections = report->sections;
            darwin_image_symbol(&guest, (uintptr_t)address, name, &start);
        }
    } else if (image && !report->in_dyld) {
        Dl_info info;
        if (dladdr((const void *)address, &info) && info.dli_sname) {
            *name = info.dli_sname;
            start = (uintptr_t)info.dli_saddr;
        }
    }
    if (*name && image->guest && **name == '_') {
        ++*name;
    }
    return *name ? start : 0;
}

static void append_image(report *report, const loaded_image *image) {
    crash_image entry = {.base = image->base, .size = image->size, .subtype = image->header->cpusubtype};
    const struct uuid_command *uuid = (const void *)find_command(image->header, LC_UUID, nullptr);
    if (uuid) {
        memcpy(entry.uuid, uuid->uuid, sizeof(entry.uuid));
    }
    append(report, &entry, sizeof(entry));
    append_string(report, (uint64_t)image->path);
}

// MARK: - Messages

// The layout of __crash_info (CrashReporterClient.h, version 5).
typedef struct {
    uint64_t version;
    uint64_t message;
    uint64_t signature;
    uint64_t backtrace;
    uint64_t message2;
    uint64_t thread;
    uint64_t dialog_mode;
    uint64_t abort_cause;
} crash_info;

static void append_message(report *report, const char *path, uint64_t address) {
    char text[1024];
    size_t length = copy_string(address, text, sizeof(text));
    if (length) {
        append_string(report, (uint64_t)path);
        append(report, text, length + 1);
        ++report->header.message_count;
    }
}

static void append_messages(report *report) {
    static const char *const segments[] = {"__DATA", "__DATA_DIRTY"};
    each_image(report, ^bool(const loaded_image *image) {
        for (size_t i = 0; i < sizeof(segments) / sizeof(*segments); ++i) {
            unsigned long size;
            crash_info info;
            const void *section = getsectiondata(image->header, segments[i], "__crash_info", &size);
            if (section && size >= offsetof(crash_info, thread) &&
                copy_memory((uint64_t)section, &info, offsetof(crash_info, thread))) {
                append_message(report, image->path, info.message);
                append_message(report, image->path, info.message2);
            }
        }
        return true;
    });
}

// MARK: - Threads

static void append_frame(report *report, crash_thread *thread, uint64_t address) {
    const char *name;
    crash_frame frame = {.address = address, .symbol = symbol_of(report, address, &name)};
    append(report, &frame, sizeof(frame));
    append(report, name ?: "", name ? strlen(name) + 1 : 1);
    ++thread->frame_count;
}

static void append_thread(report *report, const arm_thread_state64_t *state, thread_t port, bool crashed) {
    crash_thread thread = {
        .fp = strip(arm_thread_state64_get_fp(*state)),
        .lr = strip((uint64_t)arm_thread_state64_get_lr(*state)),
        .sp = strip(arm_thread_state64_get_sp(*state)),
        .pc = strip((uint64_t)arm_thread_state64_get_pc(*state)),
        .cpsr = state->__cpsr,
        .crashed = crashed,
    };
    memcpy(thread.x, state->__x, sizeof(thread.x));
    thread_identifier_info_data_t identifier;
    mach_msg_type_number_t count = THREAD_IDENTIFIER_INFO_COUNT;
    if (thread_info(port, THREAD_IDENTIFIER_INFO, (thread_info_t)&identifier, &count) == KERN_SUCCESS) {
        thread.id = identifier.thread_id;
    }
    thread_extended_info_data_t extended;
    count = THREAD_EXTENDED_INFO_COUNT;
    if (thread_info(port, THREAD_EXTENDED_INFO, (thread_info_t)&extended, &count) == KERN_SUCCESS) {
        strlcpy(thread.name, extended.pth_name, sizeof(thread.name));
    }
    size_t position = report->size;
    append(report, &thread, sizeof(thread));
    if (report->size == position) {
        return;
    }

    uint64_t record[2] = {};
    bool linked = thread.fp && !(thread.fp & 7) && copy_memory(thread.fp, record, sizeof(record));
    append_frame(report, &thread, thread.pc);
    // A function that has no frame of its own returns to the link register.
    const char *name;
    uint64_t function = symbol_of(report, thread.pc, &name);
    bool leaf = !function || function != symbol_of(report, thread.lr, &name);
    if (thread.lr && thread.lr != strip(record[1]) && leaf && image_of(report, thread.lr)) {
        append_frame(report, &thread, thread.lr);
    }
    uint64_t frame = thread.fp;
    while (linked && record[1] && thread.frame_count < MAX_FRAMES) {
        append_frame(report, &thread, strip(record[1]));
        uint64_t next = strip(record[0]);
        linked = next > frame && !(next & 7) && copy_memory(next, record, sizeof(record));
        frame = next;
    }
    memcpy(report->data + position, &thread, sizeof(thread));
    ++report->header.thread_count;
}

static void append_threads(report *report, const ucontext_t *context) {
    thread_t self = pthread_mach_thread_np(pthread_self());
    append_thread(report, &context->uc_mcontext->__ss, self, true);
    thread_act_array_t threads;
    mach_msg_type_number_t count;
    if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS) {
        return;
    }
    for (mach_msg_type_number_t i = 0; i < count; ++i) {
        arm_thread_state64_t state;
        mach_msg_type_number_t size = ARM_THREAD_STATE64_COUNT;
        if (threads[i] != self && report->header.thread_count < MAX_THREADS &&
            thread_suspend(threads[i]) == KERN_SUCCESS) {
            bool known =
                thread_get_state(threads[i], ARM_THREAD_STATE64, (thread_state_t)&state, &size) == KERN_SUCCESS;
            // The thread may have the lock that the names of symbols need.
            thread_resume(threads[i]);
            if (known) {
                append_thread(report, &state, threads[i], false);
            }
        }
        mach_port_deallocate(mach_task_self(), threads[i]);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)threads, count * sizeof(*threads));
}

// MARK: - Sending

static void send_report(const report *report) {
    int fd = ipc_socket(&darwin_runtime, "control.sock", false);
    if (fd < 0) {
        return;
    }
    // The host reads what this process is before it ends.
    struct timeval timeout = {.tv_sec = 5};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    ipc_packet packet = {.header = {.kind = IPC_CRASH, .size = (uint32_t)report->size},
                         .data = (uint8_t *)report->data};
    ipc_header reply;
    if (ipc_send(fd, &packet)) {
        (void)(read)(fd, &reply, sizeof(reply));
    }
    (close)(fd);
}

static bool crashes(int number) {
    switch (number) {
    case SIGILL:
    case SIGTRAP:
    case SIGABRT:
    case SIGFPE:
    case SIGBUS:
    case SIGSEGV:
    case SIGSYS:
        return true;
    default:
        return false;
    }
}

// The process whose report is made, by the first of its threads that crashed.
static _Atomic pid_t reporting;

void darwin_crash_report_reset(void) {
    reporting = 0;
}

void darwin_crash_report(int number, const siginfo_t *info, const ucontext_t *context) {
    DARWIN_HOST_BYPASS;
    pid_t process = getpid();
    if (!crashes(number) || !darwin_crash_reporting() || atomic_exchange(&reporting, process) == process) {
        return;
    }
    report *report = (mmap)(nullptr, REPORT_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (report == MAP_FAILED) {
        return;
    }
    task_dyld_info_data_t dyld;
    mach_msg_type_number_t count = TASK_DYLD_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_DYLD_INFO, (task_info_t)&dyld, &count) == KERN_SUCCESS) {
        report->host = (const void *)dyld.all_image_info_addr;
    }
    uint64_t pc = strip((uint64_t)arm_thread_state64_get_pc(context->uc_mcontext->__ss));
    size_t cache_size = 0;
    report->header = (crash_header){
        .signal = number,
        .fault = number != SIGABRT && number != SIGSYS && info->si_code != SI_USER && info->si_code != 0,
        .address = number == SIGSEGV || number == SIGBUS ? context->uc_mcontext->__es.__far : pc,
        .syndrome = context->uc_mcontext->__es.__esr,
        .parent = getppid(),
        .cache_base = (uint64_t)_dyld_get_shared_cache_range(&cache_size),
    };
    report->header.cache_size = cache_size;
    _dyld_get_shared_cache_uuid(report->header.cache);
    // Its frame at the end of the main thread, which started the program, holds no lock.
    bool in_dyld = false;
    uint64_t frame = strip(arm_thread_state64_get_fp(context->uc_mcontext->__ss)), previous = 0;
    uint64_t record[2] = {0, pc};
    do {
        report->in_dyld |= in_dyld;
        const loaded_image *image = image_of(report, strip(record[1]));
        in_dyld = image && !image->guest && !strcmp(image->path, "/usr/lib/dyld");
        if (frame <= previous || (frame & 7) || !copy_memory(frame, record, sizeof(record))) {
            break;
        }
        previous = frame;
        frame = strip(record[0]);
    } while (record[1]);
    append(report, &report->header, sizeof(report->header));
    append_threads(report, context);
    for (size_t i = 0; i < report->image_count; ++i) {
        append_image(report, &report->images[i]);
    }
    report->header.image_count = (uint32_t)report->image_count;
    append_messages(report);
    memcpy(report->data, &report->header, sizeof(report->header));
    send_report(report);
    (munmap)(report, REPORT_SIZE);
}
