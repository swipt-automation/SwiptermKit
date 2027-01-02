#include "shared/program.h"

#include "shared/allocation.h"
#include "shared/container.h"
#include "shared/files.h"
#include "shared/gate.h"
#include "shared/lock.h"
#include "shared/random.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    uint32_t argc;
    uint32_t envc;
    uint32_t fd_count;
    bool session;
    bool proxy;
    bool prepared;
    fs_transfer_ref transfer;
    darwin_jit_traits jit;
    darwin_program_attributes attributes;
} program_header;

static_assert(sizeof(program_header) % alignof(launch_fd) == 0);

static void program_path(darwin_container *container, const darwin_slot *slot, char path[PATH_MAX]) {
    snprintf(path, PATH_MAX, "%s/proc/%d", container->run_path, darwin_slot_index(container, slot));
}

static size_t vector_size(char **values, uint32_t *count) {
    size_t size = 0;
    for (; values && *values; ++values) {
        size += strlen(*values) + 1;
        ++*count;
    }
    return size;
}

static size_t serialize_program(const darwin_program *program, program_header *header, void *buffer) {
    const char *exec_path = program->exec_path ?: "";
    const char *sandbox = program->sandbox ?: "";
    const char *root = program->root ?: "";
    char *cursor = (char *)buffer + sizeof(*header);
    if (header->fd_count) {
        memcpy(cursor, program->fds, header->fd_count * sizeof(*program->fds));
        cursor += header->fd_count * sizeof(*program->fds);
    }
    cursor = stpcpy(cursor, program->path) + 1;
    cursor = stpcpy(cursor, exec_path) + 1;
    cursor = stpcpy(cursor, sandbox) + 1;
    cursor = stpcpy(cursor, root) + 1;
    for (uint32_t i = 0; i < header->argc; ++i) {
        cursor = stpcpy(cursor, program->argv[i]) + 1;
    }
    uint32_t envc = 0;
    for (char *variable; envc < header->envc && (variable = program->envp[envc]); ++envc) {
        cursor = stpcpy(cursor, variable) + 1;
    }
    header->envc = envc;
    memcpy(buffer, header, sizeof(*header));
    return (size_t)(cursor - (char *)buffer);
}

static void write_inline_bytes(darwin_program_slot *entry, const void *data, size_t size) {
    uint32_t seq = (atomic_load_explicit(&entry->sequence, memory_order_relaxed) + 1) | 1;
    atomic_store_explicit(&entry->sequence, seq, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    if (size) {
        memcpy(entry->data, data, size);
    }
    entry->size = (uint32_t)size;
    atomic_store_explicit(&entry->sequence, seq + 1, memory_order_release);
}

static int read_inline_bytes(darwin_container *container, const darwin_slot *slot,
                             uint8_t buffer[DARWIN_PROGRAM_INLINE_MAX], size_t *size_out) {
    const darwin_program_slot *entry = &container->registry->programs[darwin_slot_index(container, slot)];
    for (unsigned spins = 0;; ++spins) {
        uint32_t seq = atomic_load_explicit(&entry->sequence, memory_order_acquire);
        if (seq & 1) {
            if (atomic_load_explicit(&slot->pid, memory_order_acquire) == 0) {
                return ESRCH;
            }
            if (spins > 10000) {
                return EAGAIN;
            }
            darwin_yield();
            continue;
        }
        uint32_t size = entry->size;
        if (size > DARWIN_PROGRAM_INLINE_MAX) {
            if (spins > 10000) {
                return EAGAIN;
            }
            continue;
        }
        if (size > 0) {
            memcpy(buffer, entry->data, size);
        }
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&entry->sequence, memory_order_relaxed) == seq) {
            *size_out = size;
            return 0;
        }
    }
}

static int parse_program(const void *data, size_t size, darwin_program *program) {
    if (size < sizeof(program_header)) {
        return ENOEXEC;
    }
    const program_header *header = data;
    // Darwin startup code finds envp and apple directly after argv.
    size_t pointers = (size_t)header->argc + header->envc + 4;
    char **argv = runtime_calloc(1, pointers * sizeof(char *) + size - sizeof(*header));
    if (!argv) {
        return ENOMEM;
    }
    char **envp = argv + header->argc + 1;
    launch_fd *fds = (launch_fd *)(argv + pointers);
    memcpy(fds, header + 1, size - sizeof(*header));
    char *name = (char *)(fds + header->fd_count);
    char *exec_path = name + strlen(name) + 1;
    char *sandbox = exec_path + strlen(exec_path) + 1;
    char *root = sandbox + strlen(sandbox) + 1;
    char *cursor = root + strlen(root) + 1;
    for (uint32_t i = 0; i < header->argc; ++i) {
        argv[i] = cursor;
        cursor += strlen(cursor) + 1;
    }
    for (uint32_t i = 0; i < header->envc; ++i) {
        envp[i] = cursor;
        cursor += strlen(cursor) + 1;
    }
    *program = (darwin_program){
        .path = name,
        .exec_path = *exec_path ? exec_path : name,
        .argv = argv,
        .envp = envp,
        .sandbox = *sandbox ? sandbox : nullptr,
        .root = *root ? root : nullptr,
        .session = header->session,
        .proxy = header->proxy,
        .prepared = header->prepared,
        .transfer = header->transfer,
        .fds = fds,
        .fd_count = header->fd_count,
        .jit = header->jit,
        .attributes = header->attributes,
    };
    return 0;
}

static void set_name(darwin_slot *slot, const char *path) {
    const char *leaf = strrchr(path, '/');
    strlcpy(slot->name, leaf ? leaf + 1 : path, sizeof(slot->name));
}

int darwin_program_write(darwin_container *container, darwin_slot *slot, const darwin_program *program) {
    program_header header = {
        .fd_count = program->fd_count,
        .session = program->session,
        .proxy = program->proxy,
        .prepared = program->prepared,
        .transfer = program->transfer,
        .jit = program->jit,
        .attributes = program->attributes,
    };
    const char *exec_path = program->exec_path ?: "";
    const char *sandbox = program->sandbox ?: "";
    const char *root = program->root ?: "";
    size_t size = sizeof(header) + vector_size(program->argv, &header.argc) + vector_size(program->envp, &header.envc);
    size += strlen(program->path) + strlen(exec_path) + strlen(sandbox) + strlen(root) + 4;
    size += program->fd_count * sizeof(*program->fds);
    darwin_program_slot *entry = &container->registry->programs[darwin_slot_index(container, slot)];
    if (size <= DARWIN_PROGRAM_INLINE_MAX) {
        uint32_t seq = (atomic_load_explicit(&entry->sequence, memory_order_relaxed) + 1) | 1;
        atomic_store_explicit(&entry->sequence, seq, memory_order_relaxed);
        atomic_thread_fence(memory_order_release);
        entry->size = (uint32_t)serialize_program(program, &header, entry->data);
        atomic_store_explicit(&entry->sequence, seq + 1, memory_order_release);
        set_name(slot, program->path);
        return 0;
    }
    char *buffer = runtime_malloc(size);
    if (!buffer) {
        return ENOMEM;
    }
    size = serialize_program(program, &header, buffer);
    char path[PATH_MAX], temp[PATH_MAX];
    program_path(container, slot, path);
    uint64_t unique;
    getentropy(&unique, sizeof(unique));
    snprintf(temp, sizeof(temp), "%s.%llx", path, unique);
    int fd = open(temp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    int code = fd < 0 || fchmod(fd, 0600) != 0 ? errno : darwin_write_all(fd, buffer, size);
    runtime_free(buffer);
    if (fd >= 0) {
        (close)(fd);
        if (code == 0 && rename(temp, path) != 0) {
            code = errno;
        }
        if (code != 0) {
            unlink(temp);
        }
    }
    if (code == 0) {
        write_inline_bytes(entry, nullptr, 0);
        set_name(slot, program->path);
    }
    return code;
}
DARWIN_ENTRY(darwin_program_write)

int darwin_program_link(darwin_container *container, const darwin_slot *from, darwin_slot *to) {
    if (from == to) {
        return 0;
    }
    memcpy(to->name, from->name, sizeof(to->name));
    darwin_program_slot *target_entry = &container->registry->programs[darwin_slot_index(container, to)];
    uint32_t seq = (atomic_load_explicit(&target_entry->sequence, memory_order_relaxed) + 1) | 1;
    atomic_store_explicit(&target_entry->sequence, seq, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    size_t size = 0;
    int code = read_inline_bytes(container, from, target_entry->data, &size);
    target_entry->size = code == 0 ? (uint32_t)size : 0;
    atomic_store_explicit(&target_entry->sequence, seq + 1, memory_order_release);
    if (code || size > 0) {
        return code;
    }
    char source[PATH_MAX], target[PATH_MAX];
    program_path(container, from, source);
    program_path(container, to, target);
    unlink(target);
    return link(source, target) == 0 ? 0 : errno;
}
DARWIN_ENTRY(darwin_program_link)

void darwin_program_free(darwin_program *program) {
    runtime_free(program->argv);
    *program = (darwin_program){};
}
DARWIN_ENTRY(darwin_program_free)

int darwin_program_read(darwin_container *container, const darwin_slot *slot, darwin_program *program) {
    uint8_t *copy = runtime_malloc(DARWIN_PROGRAM_INLINE_MAX);
    if (!copy) {
        return ENOMEM;
    }
    size_t size = 0;
    int code = read_inline_bytes(container, slot, copy, &size);
    if (code == 0 && size > 0) {
        code = parse_program(copy, size, program);
        runtime_free(copy);
        return code;
    }
    runtime_free(copy);
    if (code) {
        return code;
    }
    char path[PATH_MAX];
    program_path(container, slot, path);
    void *data;
    code = darwin_map_file(path, &data, &size);
    if (code) {
        return code;
    }
    code = parse_program(data, size, program);
    munmap(data, size);
    return code;
}
DARWIN_ENTRY(darwin_program_read)
