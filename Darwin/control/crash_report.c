// Writes the crash reports of the container in the format of ReportCrash, which Console and Xcode read.
#include "control/crash.h"

#include "shared/crash.h"
#include "shared/directory.h"
#include "shared/identity.h"
#include "shared/log.h"
#include "shared/namespace.h"
#include "shared/plist.h"
#include "shared/program.h"

#include <ctype.h>
#include <mach/arm/exception.h>
#include <mach/machine.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

typedef struct {
    crash_image header;
    const char *path;
} image;

typedef struct {
    darwin_container *container;
    ipc_packet *packet;
    crash_header header;
    image *images;
    // Those with what follows them.
    size_t threads;
    size_t messages;
    pid_t pid;
    darwin_cred cred;
    char name[DARWIN_PROCESS_NAME_SIZE];
    char parent[DARWIN_PROCESS_NAME_SIZE];
    char path[DARWIN_PATH_MAX];
    xpc_object_t info;
    struct timeval time;
    uuid_string_t incident;
    FILE *file;
} report;

static bool take(ipc_packet *packet, void *out, size_t size) {
    const void *data = ipc_take(packet, size);
    if (data) {
        memcpy(out, data, size);
    }
    return data;
}

static bool parse(report *report) {
    ipc_packet *packet = report->packet;
    if (!take(packet, &report->header, sizeof(report->header))) {
        return false;
    }
    report->threads = packet->offset;
    for (uint32_t i = 0; i < report->header.thread_count; ++i) {
        crash_thread thread;
        if (!take(packet, &thread, sizeof(thread))) {
            return false;
        }
        for (uint32_t j = 0; j < thread.frame_count; ++j) {
            if (!ipc_take(packet, sizeof(crash_frame)) || !ipc_string(packet)) {
                return false;
            }
        }
    }
    if (report->header.image_count > packet->header.size / sizeof(crash_image)) {
        return false;
    }
    report->images = calloc(report->header.image_count + 1, sizeof(*report->images));
    for (uint32_t i = 0; i < report->header.image_count; ++i) {
        image *image = &report->images[i];
        if (!take(packet, &image->header, sizeof(image->header)) || !(image->path = ipc_string(packet))) {
            return false;
        }
    }
    report->messages = packet->offset;
    return true;
}

// MARK: - JSON

static void write_string(FILE *file, const char *string) {
    fputc('"', file);
    for (const uint8_t *byte = (const uint8_t *)string; *byte; ++byte) {
        if (*byte == '"' || *byte == '\\') {
            fprintf(file, "\\%c", *byte);
        } else if (*byte < 0x20) {
            fprintf(file, "\\u%04x", *byte);
        } else {
            fputc(*byte, file);
        }
    }
    fputc('"', file);
}

static void write_member(FILE *file, const char *key, const char *value) {
    fprintf(file, "\"%s\":", key);
    write_string(file, value);
    fputc(',', file);
}

static const char *leaf(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static const char *format_time(const struct timeval *time, bool precise, char out[64]) {
    struct tm local;
    localtime_r(&time->tv_sec, &local);
    char date[32], zone[16];
    strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", &local);
    strftime(zone, sizeof(zone), "%z", &local);
    if (precise) {
        snprintf(out, 64, "%s.%04d %s", date, time->tv_usec / 100, zone);
    } else {
        snprintf(out, 64, "%s.00 %s", date, zone);
    }
    return out;
}

// MARK: - Contents

static const char *info_string(const report *report, const char *key) {
    return (report->info ? xpc_dictionary_get_string(report->info, key) : nullptr) ?: "";
}

// The main executable is the one of the program, which a frame of the main thread names.
static const image *main_image(const report *report) {
    for (uint32_t i = 0; i < report->header.image_count; ++i) {
        if (!strcmp(report->images[i].path, report->path)) {
            return &report->images[i];
        }
    }
    return nullptr;
}

static void write_header(const report *report) {
    const darwin_identity *identity = darwin_identity_current();
    FILE *file = report->file;
    char time[64], os[128];
    uuid_string_t slice = "00000000-0000-0000-0000-000000000000";
    const image *main = main_image(report);
    if (main) {
        uuid_unparse_lower(main->header.uuid, slice);
    }
    snprintf(os, sizeof(os), "%s %s (%s)", identity->product_name, identity->product_version, identity->build_version);
    fputc('{', file);
    write_member(file, "app_name", report->name);
    write_member(file, "timestamp", format_time(&report->time, false, time));
    write_member(file, "app_version", info_string(report, "CFBundleShortVersionString"));
    write_member(file, "slice_uuid", slice);
    write_member(file, "build_version", info_string(report, "CFBundleVersion"));
    fputs("\"platform\":1,", file);
    if (*info_string(report, "CFBundleIdentifier")) {
        write_member(file, "bundleID", info_string(report, "CFBundleIdentifier"));
    }
    fputs("\"share_with_app_devs\":0,\"is_first_party\":0,\"bug_type\":\"309\",", file);
    write_member(file, "os_version", os);
    fputs("\"roots_installed\":0,", file);
    write_member(file, "incident_id", report->incident);
    fputs("\"name\":", file);
    write_string(file, report->name);
    fputs("}\n", file);
}

typedef struct {
    const char *type;
    const char *subtype;
    uint64_t codes[2];
} exception;

static exception exception_of(const crash_header *header) {
    enum : uint64_t { ALIGNMENT_FAULT = 0x21, FAULT_STATUS = 0x3F };

    if (header->fault) {
        switch (header->signal) {
        case SIGSEGV:
            return (exception){"EXC_BAD_ACCESS", "KERN_INVALID_ADDRESS", {1, header->address}};
        case SIGBUS:
            return (header->syndrome & FAULT_STATUS) == ALIGNMENT_FAULT
                       ? (exception){"EXC_BAD_ACCESS", "EXC_ARM_DA_ALIGN", {EXC_ARM_DA_ALIGN, header->address}}
                       : (exception){"EXC_BAD_ACCESS", "KERN_PROTECTION_FAILURE", {2, header->address}};
        case SIGTRAP:
            return (exception){"EXC_BREAKPOINT", nullptr, {1, header->address}};
        case SIGILL:
            return (exception){"EXC_BAD_INSTRUCTION", nullptr, {1, header->address}};
        case SIGFPE:
            return (exception){"EXC_ARITHMETIC", nullptr, {1, header->address}};
        default:
            break;
        }
    }
    return (exception){.type = "EXC_CRASH"};
}

static void write_exception(const report *report) {
    const crash_header *header = &report->header;
    FILE *file = report->file;
    exception exception = exception_of(header);
    char name[16];
    snprintf(name, sizeof(name), "SIG%s", sys_signame[header->signal]);
    for (char *letter = name; *letter; ++letter) {
        *letter = (char)toupper(*letter);
    }
    fprintf(file, "\"exception\":{\"codes\":\"0x%016llx, 0x%016llx\",\"rawCodes\":[%llu,%llu],", exception.codes[0],
            exception.codes[1], exception.codes[0], exception.codes[1]);
    if (exception.subtype) {
        fprintf(file, "\"subtype\":\"%s at 0x%016llx\",", exception.subtype, header->address);
    }
    fprintf(file, "\"type\":\"%s\",\"signal\":\"%s\"},\n", exception.type, name);
    fprintf(file, "\"termination\":{\"flags\":0,\"code\":%d,\"namespace\":\"SIGNAL\",", header->signal);
    write_member(file, "indicator", strsignal(header->signal));
    write_member(file, "byProc", header->fault ? "exc handler" : report->name);
    fprintf(file, "\"byPid\":%d},\n", report->pid);
}

static void describe_syndrome(uint64_t syndrome, char *out, size_t size) {
    enum : uint64_t { INSTRUCTION_ABORT = 0x20, DATA_ABORT = 0x24, BREAKPOINT = 0x3C, WRITE = 1 << 6 };

    static const char *const faults[] = {"Address size fault", "Translation fault", "Access flag fault",
                                         "Permission fault"};
    uint64_t status = syndrome & 0x3F;
    const char *fault = status < 16 ? faults[status >> 2] : status == 0x21 ? "Alignment fault" : "fault";
    *out = '\0';
    switch (syndrome >> 26) {
    case DATA_ABORT:
    case DATA_ABORT + 1:
        snprintf(out, size, "(Data Abort) byte %s %s", syndrome & WRITE ? "write" : "read", fault);
        break;
    case INSTRUCTION_ABORT:
    case INSTRUCTION_ABORT + 1:
        snprintf(out, size, "(Instruction Abort) %s", fault);
        break;
    case BREAKPOINT:
        snprintf(out, size, "(Breakpoint) brk %llu", syndrome & 0xFFFF);
        break;
    }
}

static void write_state(const report *report, const crash_thread *thread) {
    FILE *file = report->file;
    fputs("\"threadState\":{\"x\":[", file);
    for (size_t i = 0; i < sizeof(thread->x) / sizeof(*thread->x); ++i) {
        fprintf(file, "%s{\"value\":%llu}", i ? "," : "", thread->x[i]);
    }
    fprintf(file,
            "],\"flavor\":\"ARM_THREAD_STATE64\",\"lr\":{\"value\":%llu},\"cpsr\":{\"value\":%u},"
            "\"fp\":{\"value\":%llu},\"sp\":{\"value\":%llu},",
            thread->lr, thread->cpsr, thread->fp, thread->sp);
    char description[96];
    describe_syndrome(report->header.syndrome, description, sizeof(description));
    fprintf(file, "\"esr\":{\"value\":%llu", report->header.syndrome);
    if (*description) {
        fprintf(file, ",\"description\":\"%s\"", description);
    }
    fprintf(file, "},\"pc\":{\"value\":%llu,\"matchesCrashFrame\":1},\"far\":{\"value\":%llu}},", thread->pc,
            report->header.address);
}

static uint32_t image_index(const report *report, uint64_t address) {
    uint32_t index = 0;
    while (index < report->header.image_count &&
           address - report->images[index].header.base >= report->images[index].header.size) {
        ++index;
    }
    return index;
}

static void write_threads(const report *report) {
    FILE *file = report->file;
    ipc_packet *packet = report->packet;
    packet->offset = report->threads;
    uint32_t crashed = 0;
    fputs("\"threads\":[", file);
    for (uint32_t i = 0; i < report->header.thread_count; ++i) {
        crash_thread thread;
        take(packet, &thread, sizeof(thread));
        fprintf(file, "%s{", i ? ",\n" : "");
        if (thread.crashed) {
            crashed = i;
            fputs("\"triggered\":true,", file);
        }
        fprintf(file, "\"id\":%llu,", thread.id);
        if (*thread.name) {
            thread.name[sizeof(thread.name) - 1] = '\0';
            write_member(file, "name", thread.name);
        }
        if (thread.crashed) {
            write_state(report, &thread);
        }
        fputs("\"frames\":[", file);
        for (uint32_t j = 0; j < thread.frame_count; ++j) {
            crash_frame frame;
            take(packet, &frame, sizeof(frame));
            const char *symbol = ipc_string(packet);
            uint32_t index = image_index(report, frame.address);
            fprintf(file, "%s{\"imageOffset\":%llu,", j ? "," : "", frame.address - report->images[index].header.base);
            if (*symbol) {
                write_member(file, "symbol", symbol);
                fprintf(file, "\"symbolLocation\":%llu,", frame.address - frame.symbol);
            }
            fprintf(file, "\"imageIndex\":%u}", index);
        }
        fputs("]}", file);
    }
    fprintf(file, "],\n\"faultingThread\":%u,\n", crashed);
}

static void write_images(const report *report) {
    FILE *file = report->file;
    fputs("\"usedImages\":[", file);
    for (uint32_t i = 0; i < report->header.image_count; ++i) {
        const image *image = &report->images[i];
        uuid_string_t uuid;
        uuid_unparse_lower(image->header.uuid, uuid);
        bool arm64e = (image->header.subtype & ~CPU_SUBTYPE_MASK) == CPU_SUBTYPE_ARM64E;
        fprintf(file, "{\"source\":\"P\",\"arch\":\"%s\",\"base\":%llu,\"size\":%llu,\"uuid\":\"%s\",",
                arm64e ? "arm64e" : "arm64", image->header.base, image->header.size, uuid);
        write_member(file, "path", image->path);
        fputs("\"name\":", file);
        write_string(file, leaf(image->path));
        fputs("},\n", file);
    }
    // For the frames outside of all images.
    fputs("{\"size\":0,\"source\":\"A\",\"base\":0,\"uuid\":\"00000000-0000-0000-0000-000000000000\"}],\n", file);
    uuid_string_t cache;
    uuid_unparse_lower(report->header.cache, cache);
    fprintf(file, "\"sharedCache\":{\"base\":%llu,\"size\":%llu,\"uuid\":\"%s\"},\n", report->header.cache_base,
            report->header.cache_size, cache);
}

static void write_messages(const report *report) {
    if (!report->header.message_count) {
        return;
    }
    FILE *file = report->file;
    ipc_packet *packet = report->packet;
    packet->offset = report->messages;
    fputs("\"asi\":{", file);
    const char *previous = nullptr;
    for (uint32_t i = 0; i < report->header.message_count; ++i) {
        const char *path = ipc_string(packet), *message = path ? ipc_string(packet) : nullptr;
        if (!message) {
            break;
        }
        // An image has both of its messages next to each other.
        if (previous && !strcmp(previous, path)) {
            fputc(',', file);
        } else {
            fputs(previous ? "]," : "", file);
            write_string(file, leaf(path));
            fputs(":[", file);
        }
        write_string(file, message);
        previous = path;
    }
    fputs(previous ? "]},\n" : "},\n", file);
}

static void write_body(const report *report) {
    const darwin_identity *identity = darwin_identity_current();
    FILE *file = report->file;
    char time[64];
    fprintf(file, "{\"uptime\":%ld,\"procRole\":\"Unspecified\",\"version\":2,\"userID\":%u,\"deployVersion\":210,\n",
            report->time.tv_sec - report->container->registry->boot_time.tv_sec, report->cred.uid);
    write_member(file, "modelCode", identity->model);
    fprintf(file, "\"osVersion\":{\"train\":\"%s %s\",\"build\":\"%s\",\"releaseType\":\"User\"},\n",
            identity->product_name, identity->product_version, identity->build_version);
    write_member(file, "captureTime", format_time(&report->time, true, time));
    write_member(file, "incident", report->incident);
    fprintf(file,
            "\"pid\":%d,\"translated\":false,\"cpuType\":\"ARM-64\",\"roots_installed\":0,\"bug_type\":\"309\",\n",
            report->pid);
    write_member(file, "procName", report->name);
    write_member(file, "procPath", report->path);
    if (*info_string(report, "CFBundleIdentifier")) {
        fputs("\"bundleInfo\":{", file);
        write_member(file, "CFBundleShortVersionString", info_string(report, "CFBundleShortVersionString"));
        write_member(file, "CFBundleVersion", info_string(report, "CFBundleVersion"));
        fputs("\"CFBundleIdentifier\":", file);
        write_string(file, info_string(report, "CFBundleIdentifier"));
        fputs("},\n", file);
    }
    if (*report->parent) {
        write_member(file, "parentProc", report->parent);
    }
    fprintf(file, "\"parentPid\":%d,\n", report->header.parent);
    write_exception(report);
    write_messages(report);
    write_threads(report);
    write_images(report);
    fputs("\"legacyInfo\":{\"threadTriggered\":{}}}\n", file);
}

// MARK: - Files

// Finds the property list of the bundle whose main executable the program is.
static xpc_object_t bundle_info(darwin_container *container, const char *path) {
    static const char directory[] = "/Contents/MacOS/";
    const char *end = strstr(path, directory);
    char file[DARWIN_PATH_MAX];
    DARWIN_NODE(node);
    if (!end || strchr(end + strlen(directory), '/') ||
        snprintf(file, sizeof(file), "%.*s/Contents/Info.plist", (int)(end - path), path) >= (int)sizeof(file) ||
        !darwin_namespace_resolve(container, file, true, &node)) {
        return nullptr;
    }
    return darwin_plist_load(&node);
}

static int store(const report *report, const void *data, size_t size) {
    enum : uid_t { FIRST_USER = 500 };

    darwin_container *container = report->container;
    char home[DARWIN_PATH_MAX] = "", directory[DARWIN_PATH_MAX], path[DARWIN_PATH_MAX], date[32];
    bool user = report->cred.uid >= FIRST_USER && darwin_users_home(container, report->cred.uid, home, nullptr) == 0;
    snprintf(directory, sizeof(directory), "%s/Library/Logs/DiagnosticReports", user ? home : "");
    int error = swipterm_darwin_make_directory(container, directory, user ? 0700 : 0775, true);
    if (error) {
        return error;
    }
    struct tm local;
    localtime_r(&report->time.tv_sec, &local);
    strftime(date, sizeof(date), "%Y-%m-%d-%H%M%S", &local);
    snprintf(path, sizeof(path), "%s/%s-%s.ips", directory, report->name, date);
    DARWIN_NODE(node);
    if (darwin_namespace_resolve(container, path, false, &node) && node.exists) {
        snprintf(path, sizeof(path), "%s/%s-%s.%d.ips", directory, report->name, date, report->pid);
    }
    return swipterm_darwin_write_file(container, path, data, size, user ? 0600 : 0640);
}

void darwin_crash_received(darwin_container *container, pid_t pid, ipc_packet *packet) {
    report report = {.container = container, .packet = packet, .pid = pid};
    darwin_slot *slot = darwin_member(container->registry, pid);
    darwin_program program = {};
    if (!slot || !darwin_slot_read(slot, pid, &report.cred) || !parse(&report) || report.header.signal <= 0 ||
        report.header.signal >= NSIG) {
        free(report.images);
        return;
    }
    strlcpy(report.name, slot->name, sizeof(report.name));
    if (darwin_program_read(container, slot, &program) == 0) {
        strlcpy(report.path, program.path, sizeof(report.path));
        strlcpy(report.name, leaf(program.path), sizeof(report.name));
        darwin_program_free(&program);
    }
    const darwin_slot *parent = darwin_member(container->registry, report.header.parent);
    if (parent) {
        strlcpy(report.parent, parent->name, sizeof(report.parent));
    } else if (report.header.parent == 1) {
        strlcpy(report.parent, "launchd", sizeof(report.parent));
    }
    report.info = bundle_info(container, report.path);
    gettimeofday(&report.time, nullptr);
    uuid_t incident;
    uuid_generate_random(incident);
    uuid_unparse_upper(incident, report.incident);
    char *data;
    size_t size;
    report.file = open_memstream(&data, &size);
    write_header(&report);
    write_body(&report);
    fclose(report.file);
    int error = store(&report, data, size);
    if (error) {
        darwin_log("%s: write the crash report: %s\n", report.name, strerror(error));
    }
    free(data);
    if (report.info) {
        xpc_release(report.info);
    }
    free(report.images);
}
