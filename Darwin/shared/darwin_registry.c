#include "darwin_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <unistd.h>

extern int proc_pidinfo(int pid, int flavor, uint64_t arg, void *buffer, int size);

static uint64_t unique_id(pid_t pid) {
    struct {
        uint8_t uuid[16];
        uint64_t unique_id;
        uint64_t parent_id;
        int32_t version;
        uint32_t reserved[5];
    } info;
    // PROC_PIDUNIQIDENTIFIERINFO
    return proc_pidinfo(pid, 17, 0, &info, sizeof(info)) == sizeof(info) ? info.unique_id : 0;
}

static int registry_create(int fd, int *maximum) {
    struct rlimit limit;
    size_t length = sizeof(*maximum);
    if (getrlimit(RLIMIT_NOFILE, &limit) || sysctlbyname("kern.maxfilesperproc", maximum, &length, nullptr, 0)) {
        return errno;
    }
    if (limit.rlim_max < (rlim_t)*maximum) {
        *maximum = (int)limit.rlim_max;
    }
    if (*maximum <= DARWIN_RESERVED_FDS) {
        return EMFILE;
    }
    *maximum -= DARWIN_RESERVED_FDS;
    return ftruncate(fd, sizeof(darwin_registry)) ? errno : 0;
}

int darwin_registry_map(darwin_container *container, bool create) {
    const uint32_t magic = 0x53575247, version = 6;
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/registry", container->run_path);
    int fd = open(path, O_RDWR | O_CLOEXEC | (create ? O_CREAT | O_EXCL : 0), 0600);
    if (fd < 0) {
        return errno;
    }
    int code = 0, maximum = 0;
    if (create) {
        code = registry_create(fd, &maximum);
    } else {
        struct stat st;
        if (fstat(fd, &st)) {
            code = errno;
        } else if (st.st_size < (off_t)sizeof(darwin_registry)) {
            code = EINVAL;
        }
    }
    if (code) {
        close(fd);
        return code;
    }
    darwin_registry *registry = mmap(nullptr, sizeof(*registry), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    code = registry == MAP_FAILED ? errno : 0;
    close(fd);
    if (code) {
        return code;
    }
    if (create) {
        registry->version = version;
        registry->magic = magic;
        registry->max_files = maximum;
    } else if (registry->magic != magic || registry->version != version) {
        munmap(registry, sizeof(*registry));
        return EINVAL;
    }
    container->registry = registry;
    container->system_path = registry->system_path;
    container->data_path = registry->data_path;
    container->runner_path = registry->runner_path;
    return 0;
}

static bool slot_alive(const darwin_slot *slot, pid_t pid) {
    uint64_t id = unique_id(pid);
    return id != 0 && id == slot->unique_id;
}

bool darwin_member_next(const darwin_registry *registry, const darwin_slot **slot, pid_t *pid) {
    const darwin_slot *next = *slot ? *slot + 1 : registry->slots;
    for (; next < registry->slots + DARWIN_SLOT_COUNT; ++next) {
        pid_t candidate = next->pid;
        if (candidate > 0 && slot_alive(next, candidate)) {
            *slot = next;
            *pid = candidate;
            return true;
        }
    }
    return false;
}

darwin_slot *darwin_member(darwin_registry *registry, pid_t pid) {
    if (pid > 0) {
        for (size_t i = 0; i < DARWIN_SLOT_COUNT; ++i) {
            darwin_slot *slot = &registry->slots[i];
            if (slot->pid == pid && slot_alive(slot, pid)) {
                return slot;
            }
        }
    }
    return nullptr;
}

void darwin_slot_load(const darwin_slot *slot, darwin_cred *cred) {
    for (size_t i = 0; i < sizeof(*cred) / sizeof(uint32_t); ++i) {
        uint32_t word = atomic_load_explicit(&slot->credentials[i], memory_order_relaxed);
        memcpy((uint8_t *)cred + i * sizeof(word), &word, sizeof(word));
    }
}

bool darwin_slot_read(const darwin_slot *slot, pid_t pid, darwin_cred *cred) {
    while (slot->pid == pid) {
        uint32_t sequence = atomic_load_explicit(&slot->sequence, memory_order_acquire);
        if (sequence & 1) {
            if (!slot_alive(slot, pid)) {
                return false;
            }
            continue;
        }
        darwin_slot_load(slot, cred);
        atomic_thread_fence(memory_order_acquire);
        if (slot->sequence == sequence && slot->pid == pid) {
            return true;
        }
    }
    return false;
}

void darwin_slot_write(darwin_slot *slot, const darwin_cred *cred) {
    atomic_fetch_add(&slot->sequence, 1);
    for (size_t i = 0; i < sizeof(*cred) / sizeof(uint32_t); ++i) {
        uint32_t word;
        memcpy(&word, (const uint8_t *)cred + i * sizeof(word), sizeof(word));
        atomic_store_explicit(&slot->credentials[i], word, memory_order_relaxed);
    }
    atomic_fetch_add_explicit(&slot->sequence, 1, memory_order_release);
}

int darwin_slot_index(darwin_container *container, const darwin_slot *slot) {
    return (int)(slot - container->registry->slots);
}

static void program_path(darwin_container *container, const darwin_slot *slot, char path[PATH_MAX]) {
    snprintf(path, PATH_MAX, "%s/proc/%d", container->run_path, darwin_slot_index(container, slot));
}

darwin_slot *darwin_slot_claim(darwin_container *container, const darwin_cred *cred) {
    pid_t owner = -getpid();
    for (int i = 0; i < DARWIN_SLOT_COUNT; ++i) {
        darwin_slot *slot = &container->registry->slots[i];
        pid_t pid = slot->pid;
        if (pid < 0 && (kill(-pid, 0) == 0 || errno != ESRCH)) {
            continue;
        }
        if (pid > 0 && slot_alive(slot, pid)) {
            continue;
        }
        if (!atomic_compare_exchange_strong(&slot->pid, &pid, owner)) {
            continue;
        }
        slot->max_files = container->registry->max_files;
        slot->unique_id = 0;
        slot->dyld_info = 0;
        slot->sequence = 0;
        slot->responsible = 0;
        slot->quarantine = 0;
        darwin_slot_write(slot, cred);
        return slot;
    }
    errno = EAGAIN;
    return nullptr;
}

int darwin_slot_publish(darwin_slot *slot, pid_t pid) {
    uint64_t id = unique_id(pid);
    if (id == 0) {
        return ESRCH;
    }
    slot->unique_id = id;
    slot->pid = pid;
    return 0;
}

void darwin_slot_release(darwin_slot *slot) {
    slot->pid = 0;
}

typedef struct {
    uint32_t argc;
    uint32_t envc;
    bool session;
    bool proxy;
    bool prepared;
} program_header;

static size_t vector_size(char **values, uint32_t *count) {
    size_t size = 0;
    for (; values && *values; ++values) {
        size += strlen(*values) + 1;
        ++*count;
    }
    return size;
}

int darwin_program_write(darwin_container *container, const darwin_slot *slot, const darwin_program *program) {
    program_header header = {.session = program->session, .proxy = program->proxy, .prepared = program->prepared};
    const char *exec_path = program->exec_path ?: "";
    const char *sandbox = program->sandbox ?: "";
    size_t size = sizeof(header) + vector_size(program->argv, &header.argc) + vector_size(program->envp, &header.envc);
    size += strlen(program->path) + strlen(exec_path) + strlen(sandbox) + 3;
    char *buffer = malloc(size);
    if (!buffer) {
        return ENOMEM;
    }
    memcpy(buffer, &header, sizeof(header));
    char *cursor = buffer + sizeof(header);
    cursor = stpcpy(cursor, program->path) + 1;
    cursor = stpcpy(cursor, exec_path) + 1;
    cursor = stpcpy(cursor, sandbox) + 1;
    for (uint32_t i = 0; i < header.argc; ++i) {
        cursor = stpcpy(cursor, program->argv[i]) + 1;
    }
    for (uint32_t i = 0; i < header.envc; ++i) {
        cursor = stpcpy(cursor, program->envp[i]) + 1;
    }
    char path[PATH_MAX], temp[PATH_MAX];
    program_path(container, slot, path);
    snprintf(temp, sizeof(temp), "%s.XXXXXX", path);
    int fd = mkostemp(temp, O_CLOEXEC);
    int code = fd < 0 || fchmod(fd, 0600) != 0 ? errno : darwin_write_all(fd, buffer, size);
    free(buffer);
    if (fd >= 0) {
        close(fd);
        if (code == 0 && rename(temp, path) != 0) {
            code = errno;
        }
        if (code != 0) {
            unlink(temp);
        }
    }
    return code;
}

int darwin_program_link(darwin_container *container, const darwin_slot *from, const darwin_slot *to) {
    char source[PATH_MAX], target[PATH_MAX];
    program_path(container, from, source);
    program_path(container, to, target);
    unlink(target);
    return link(source, target) == 0 ? 0 : errno;
}

void darwin_program_free(darwin_program *program) {
    free(program->argv);
    *program = (darwin_program){};
}

int darwin_program_read(darwin_container *container, const darwin_slot *slot, darwin_program *program) {
    char path[PATH_MAX];
    program_path(container, slot, path);
    void *data;
    size_t size;
    int code = darwin_map_file(path, &data, &size);
    if (code) {
        return code;
    }
    const program_header *header = data;
    // Darwin startup code finds envp and apple directly after argv.
    size_t pointers = (size_t)header->argc + header->envc + 4;
    char **argv = calloc(1, pointers * sizeof(char *) + size - sizeof(*header));
    if (!argv) {
        munmap(data, size);
        return ENOMEM;
    }
    char **envp = argv + header->argc + 1;
    char *name = (char *)(argv + pointers);
    memcpy(name, header + 1, size - sizeof(*header));
    char *exec_path = name + strlen(name) + 1;
    char *sandbox = exec_path + strlen(exec_path) + 1;
    char *cursor = sandbox + strlen(sandbox) + 1;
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
        .session = header->session,
        .proxy = header->proxy,
        .prepared = header->prepared,
    };
    munmap(data, size);
    return 0;
}
