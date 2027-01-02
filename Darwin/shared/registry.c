#include "shared/registry.h"

#include "shared/allocation.h"
#include "shared/container.h"
#include "shared/gate.h"
#include "shared/log.h"
#include "shared/proc_info.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

bool darwin_registry_virtual;
DARWIN_UNGATED(darwin_registry_virtual)

static uint64_t unique_id(pid_t pid, bool zombie) {
    struct {
        uint8_t uuid[16];
        uint64_t unique_id;
        uint64_t parent_id;
        int32_t version;
        uint32_t reserved[5];
    } info;

    int size = proc_pidinfo(pid, XNU_PROC_PIDUNIQIDENTIFIERINFO, zombie, &info, sizeof(info));
    return size == sizeof(info) ? info.unique_id : 0;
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
    if (*maximum > DARWIN_MAX_FILES + DARWIN_RESERVED_FDS) {
        *maximum = DARWIN_MAX_FILES + DARWIN_RESERVED_FDS;
    }
    if (*maximum <= DARWIN_RESERVED_FDS) {
        return EMFILE;
    }
    *maximum -= DARWIN_RESERVED_FDS;
    return ftruncate(fd, sizeof(darwin_registry)) ? errno : 0;
}

int darwin_registry_map(darwin_container *container, bool create, char **error_message) {
    const uint32_t magic = 0x53575247, version = DARWIN_REGISTRY_VERSION;
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/registry", container->run_path);
    int fd = open(path, O_RDWR | O_CLOEXEC | (create ? O_CREAT | O_EXCL : 0), 0600);
    if (fd < 0) {
        return darwin_error(error_message, create ? "create" : "open", path, errno);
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
        (close)(fd);
        return darwin_error(error_message, create ? "initialize" : "read", path, code);
    }
    darwin_registry *registry = mmap(nullptr, sizeof(*registry), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    code = registry == MAP_FAILED ? errno : 0;
    (close)(fd);
    if (code) {
        return darwin_error(error_message, "map", path, code);
    }
    if (create) {
        registry->version = version;
        registry->magic = magic;
        registry->max_files = maximum;
        registry->virtual_processes = darwin_registry_virtual;
    } else if (registry->magic != magic || registry->version != version) {
        munmap(registry, sizeof(*registry));
        return darwin_error(error_message, "read", path, EINVAL);
    }
    container->registry = registry;
    container->system_path = registry->system_path;
    container->runner_path = registry->runner_path;
    return 0;
}
DARWIN_ENTRY(darwin_registry_map)

char *darwin_notify_name(darwin_container *container, const char *name) {
    char *prefixed = nullptr;
    const struct timespec *boot = &container->registry->boot_time;
    runtime_asprintf(&prefixed, "swipterm.%lld.%ld.%s", (long long)boot->tv_sec, boot->tv_nsec, name);
    return prefixed;
}
DARWIN_ENTRY(darwin_notify_name)

static bool slot_belongs(const darwin_slot *slot, pid_t pid, bool is_virtual, bool zombie) {
    if (is_virtual) {
        return pid > 0;
    }
    uint64_t id = unique_id(pid, zombie);
    return id != 0 && id == slot->unique_id;
}

bool darwin_member_next(const darwin_registry *registry, const darwin_slot **slot, pid_t *pid) {
    const darwin_slot *next = *slot ? *slot + 1 : registry->slots;
    for (; next < registry->slots + DARWIN_SLOT_COUNT; ++next) {
        pid_t candidate = next->pid;
        if (candidate > 0 && slot_belongs(next, candidate, registry->virtual_processes, false)) {
            *slot = next;
            *pid = candidate;
            return true;
        }
    }
    return false;
}

static darwin_slot *find_slot(darwin_registry *registry, pid_t pid, bool zombie) {
    if (pid > 0) {
        for (size_t i = 0; i < DARWIN_SLOT_COUNT; ++i) {
            darwin_slot *slot = &registry->slots[i];
            if (slot->pid == pid && slot_belongs(slot, pid, registry->virtual_processes, zombie)) {
                return slot;
            }
        }
    }
    return nullptr;
}

darwin_slot *darwin_member(darwin_registry *registry, pid_t pid) {
    return find_slot(registry, pid, false);
}
DARWIN_ENTRY(darwin_member)

darwin_slot *darwin_member_or_zombie(darwin_registry *registry, pid_t pid) {
    return find_slot(registry, pid, true);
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
            if (!slot_belongs(slot, pid, darwin_registry_virtual, false)) {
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
DARWIN_ENTRY(darwin_slot_write)

int darwin_slot_index(darwin_container *container, const darwin_slot *slot) {
    return (int)(slot - container->registry->slots);
}
DARWIN_ENTRY(darwin_slot_index)

darwin_slot *darwin_slot_claim(darwin_container *container, const darwin_cred *cred) {
    pid_t owner = -getpid();
    for (int i = 0; i < DARWIN_SLOT_COUNT; ++i) {
        darwin_slot *slot = &container->registry->slots[i];
        pid_t pid = slot->pid;
        if (darwin_registry_virtual && pid) {
            continue;
        }
        if (pid < 0 && (kill(-pid, 0) == 0 || errno != ESRCH)) {
            continue;
        }
        if (pid > 0 && slot_belongs(slot, pid, darwin_registry_virtual, true)) {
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
        slot->priority = 0;
        slot->counted_ticks = 0;
        slot->counted_energy = 0;
        slot->service = false;
        slot->transactions = 0;
        slot->process_limits[0] = slot->process_limits[1] = DARWIN_NO_LIMIT;
        darwin_program_slot *program = &container->registry->programs[i];
        uint32_t seq = (atomic_load_explicit(&program->sequence, memory_order_relaxed) + 1) | 1;
        atomic_store_explicit(&program->sequence, seq, memory_order_relaxed);
        atomic_thread_fence(memory_order_release);
        program->size = 0;
        atomic_store_explicit(&program->sequence, seq + 1, memory_order_release);
        darwin_slot_write(slot, cred);
        return slot;
    }
    errno = EAGAIN;
    return nullptr;
}
DARWIN_ENTRY(darwin_slot_claim)

int darwin_slot_publish(darwin_slot *slot, pid_t pid) {
    uint64_t id = darwin_registry_virtual ? (uint64_t)(getpid)() : unique_id(pid, false);
    if (id == 0) {
        return ESRCH;
    }
    slot->unique_id = id;
    slot->pid = pid;
    return 0;
}
DARWIN_ENTRY(darwin_slot_publish)

void darwin_slot_release(darwin_slot *slot) {
    slot->pid = 0;
}
DARWIN_ENTRY(darwin_slot_release)
