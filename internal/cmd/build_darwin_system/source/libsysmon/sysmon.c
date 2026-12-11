#include "sysmon.h"

#include <Block.h>
#include <errno.h>
#include <libproc.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/proc_info.h>
#include <sys/sysctl.h>

typedef enum {
    KIND_REQUEST,
    KIND_TABLE,
} object_kind;

typedef struct {
    _Atomic uint32_t refs;
    object_kind kind;
} object_header;

struct sysmon_row_s {
    xpc_object_t values[SYSMON_ATTR_PROC_COUNT];
};

struct sysmon_table_s {
    object_header header;
    uint64_t count;
    struct sysmon_row_s *rows;
};

struct sysmon_request_s {
    object_header header;
    uint8_t type;
    sysmon_request_handler_t handler;
    bool attributes[SYSMON_ATTR_PROC_COUNT];
};

void *sysmon_retain(void *object) {
    atomic_fetch_add(&((object_header *)object)->refs, 1);
    return object;
}

void sysmon_release(void *object) {
    object_header *header = object;
    if (atomic_fetch_sub(&header->refs, 1) != 1) {
        return;
    }
    if (header->kind == KIND_REQUEST) {
        Block_release(((sysmon_request_t)object)->handler);
    } else {
        sysmon_table_t table = object;
        for (uint64_t index = 0; index < table->count; ++index) {
            for (int attribute = 0; attribute < SYSMON_ATTR_PROC_COUNT; ++attribute) {
                if (table->rows[index].values[attribute] != nullptr) {
                    xpc_release(table->rows[index].values[attribute]);
                }
            }
        }
        free(table->rows);
    }
    free(object);
}

sysmon_request_t sysmon_request_create_with_error(uint8_t type, sysmon_request_handler_t handler) {
    sysmon_request_t request = calloc(1, sizeof(*request));
    request->header = (object_header){.refs = 1, .kind = KIND_REQUEST};
    request->type = type;
    request->handler = Block_copy(handler);
    return request;
}

void sysmon_request_add_attribute(sysmon_request_t request, uint64_t attribute) {
    if (attribute < SYSMON_ATTR_PROC_COUNT) {
        request->attributes[attribute] = true;
    }
}

// The arguments of `pid`, which only its owner and root may read.
static xpc_object_t process_arguments(pid_t pid) {
    int mib[3] = {CTL_KERN, KERN_PROCARGS2, pid};
    size_t size = 0;
    if (sysctl(mib, 3, nullptr, &size, nullptr, 0) != 0 || size < sizeof(int)) {
        return nullptr;
    }
    char *buffer = malloc(size);
    if (sysctl(mib, 3, buffer, &size, nullptr, 0) != 0 || size < sizeof(int)) {
        free(buffer);
        return nullptr;
    }
    int argc;
    memcpy(&argc, buffer, sizeof(argc));
    char *cursor = buffer + sizeof(int);
    char *end = buffer + size;
    cursor += strnlen(cursor, (size_t)(end - cursor));
    while (cursor < end && *cursor == '\0') {
        cursor++;
    }
    xpc_object_t arguments = xpc_array_create(nullptr, 0);
    for (int index = 0; index < argc && cursor < end; ++index) {
        size_t length = strnlen(cursor, (size_t)(end - cursor));
        char *argument = strndup(cursor, length);
        xpc_array_set_string(arguments, XPC_ARRAY_APPEND, argument);
        free(argument);
        cursor += length + 1;
    }
    free(buffer);
    return arguments;
}

static sysmon_table_t process_table(const sysmon_request_t request, const char **error) {
    int mib[3] = {CTL_KERN, KERN_PROC, KERN_PROC_ALL};
    size_t size = 0;
    struct kinfo_proc *processes = nullptr;
    for (;;) {
        if (sysctl(mib, 3, nullptr, &size, nullptr, 0) != 0) {
            *error = strerror(errno);
            return nullptr;
        }
        processes = realloc(processes, size);
        if (sysctl(mib, 3, processes, &size, nullptr, 0) == 0) {
            break;
        }
        if (errno != ENOMEM) {
            free(processes);
            *error = strerror(errno);
            return nullptr;
        }
    }
    uint64_t count = size / sizeof(struct kinfo_proc);
    sysmon_table_t table = calloc(1, sizeof(*table));
    table->header = (object_header){.refs = 1, .kind = KIND_TABLE};
    table->rows = calloc(count == 0 ? 1 : count, sizeof(struct sysmon_row_s));
    for (uint64_t index = 0; index < count; ++index) {
        const struct kinfo_proc *process = &processes[index];
        pid_t pid = process->kp_proc.p_pid;
        struct proc_bsdshortinfo info;
        if (proc_pidinfo(pid, PROC_PIDT_SHORTBSDINFO, 1, &info, sizeof(info)) != sizeof(info)) {
            continue;
        }
        xpc_object_t *values = table->rows[table->count++].values;
        const bool *wanted = request->attributes;
        if (wanted[SYSMON_ATTR_PROC_PID]) {
            values[SYSMON_ATTR_PROC_PID] = xpc_uint64_create((uint64_t)pid);
        }
        if (wanted[SYSMON_ATTR_PROC_PPID]) {
            values[SYSMON_ATTR_PROC_PPID] = xpc_uint64_create(info.pbsi_ppid);
        }
        if (wanted[SYSMON_ATTR_PROC_PGID]) {
            values[SYSMON_ATTR_PROC_PGID] = xpc_uint64_create(info.pbsi_pgid);
        }
        if (wanted[SYSMON_ATTR_PROC_UID]) {
            values[SYSMON_ATTR_PROC_UID] = xpc_uint64_create(info.pbsi_uid);
        }
        if (wanted[SYSMON_ATTR_PROC_RUID]) {
            values[SYSMON_ATTR_PROC_RUID] = xpc_uint64_create(info.pbsi_ruid);
        }
        if (wanted[SYSMON_ATTR_PROC_RGID]) {
            values[SYSMON_ATTR_PROC_RGID] = xpc_uint64_create(info.pbsi_rgid);
        }
        if (wanted[SYSMON_ATTR_PROC_FLAGS]) {
            values[SYSMON_ATTR_PROC_FLAGS] = xpc_uint64_create(info.pbsi_flags);
        }
        if (wanted[SYSMON_ATTR_PROC_COMM]) {
            values[SYSMON_ATTR_PROC_COMM] = xpc_string_create(info.pbsi_comm);
        }
        if (wanted[SYSMON_ATTR_PROC_TDEV]) {
            values[SYSMON_ATTR_PROC_TDEV] = xpc_uint64_create((uint32_t)process->kp_eproc.e_tdev);
        }
        if (wanted[SYSMON_ATTR_PROC_START]) {
            const struct timeval *start = &process->kp_proc.p_starttime;
            values[SYSMON_ATTR_PROC_START] =
                xpc_date_create((int64_t)start->tv_sec * NSEC_PER_SEC + (int64_t)start->tv_usec * NSEC_PER_USEC);
        }
        if (wanted[SYSMON_ATTR_PROC_ARGUMENTS]) {
            values[SYSMON_ATTR_PROC_ARGUMENTS] = process_arguments(pid);
        }
    }
    free(processes);
    return table;
}

void sysmon_request_execute(sysmon_request_t request) {
    const char *error = "unsupported request type";
    sysmon_table_t table = request->type == SYSMON_REQUEST_TYPE_PROCESS ? process_table(request, &error) : nullptr;
    request->handler(table, table == nullptr ? error : nullptr);
    if (table != nullptr) {
        sysmon_release(table);
    }
}

uint64_t sysmon_table_get_count(sysmon_table_t table) {
    return table->count;
}

sysmon_row_t sysmon_table_get_row(sysmon_table_t table, uint64_t index) {
    return index < table->count ? &table->rows[index] : nullptr;
}

xpc_object_t sysmon_row_get_value(sysmon_row_t row, uint64_t attribute) {
    return attribute < SYSMON_ATTR_PROC_COUNT ? row->values[attribute] : nullptr;
}
