#include "runner/filesystem/descriptors.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/allocation.h"
#include "shared/files.h"
#include "shared/gate.h"
#include "shared/ipc.h"

#include <dirent.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <notify.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

static uint32_t shim_notify_post(const char *name) {
    DARWIN_HOST_BYPASS;
    char *key = darwin_notify_name(&darwin_runtime, name);
    uint32_t result = notify_post(key);
    runtime_free(key);
    return result;
}
DARWIN_SHIM(notify_post)

static uint32_t shim_notify_register_check(const char *name, int *token) {
    DARWIN_HOST_BYPASS;
    char *key = darwin_notify_name(&darwin_runtime, name);
    uint32_t result = notify_register_check(key, token);
    runtime_free(key);
    return result;
}
DARWIN_SHIM(notify_register_check)

static uint32_t register_host_check(const char *name, int *token) {
    DARWIN_HOST_BYPASS;
    return notify_register_check(name, token);
}
DARWIN_SHIM_AS(swipterm_notify_register_host_check, register_host_check)

static uint32_t shim_notify_register_dispatch(const char *name, int *token, dispatch_queue_t queue,
                                              notify_handler_t handler) {
    DARWIN_HOST_BYPASS;
    char *key = darwin_notify_name(&darwin_runtime, name);
    uint32_t result = notify_register_dispatch(key, token, queue, handler);
    runtime_free(key);
    return result;
}
DARWIN_SHIM(notify_register_dispatch)

static uint32_t shim_notify_register_signal(const char *name, int signal, int *token) {
    DARWIN_HOST_BYPASS;
    char *key = darwin_notify_name(&darwin_runtime, name);
    uint32_t result = notify_register_signal(key, signal, token);
    runtime_free(key);
    return result;
}
DARWIN_SHIM(notify_register_signal)

static uint32_t shim_notify_register_mach_port(const char *name, mach_port_t *port, int flags, int *token) {
    DARWIN_HOST_BYPASS;
    char *key = darwin_notify_name(&darwin_runtime, name);
    uint32_t result = notify_register_mach_port(key, port, flags, token);
    runtime_free(key);
    return result;
}
DARWIN_SHIM(notify_register_mach_port)

static uint32_t shim_notify_register_file_descriptor(const char *name, int *fd, int flags, int *token) {
    DARWIN_HOST_BYPASS;
    char *key = darwin_notify_name(&darwin_runtime, name);
    uint32_t result = notify_register_file_descriptor(key, fd, flags, token);
    runtime_free(key);
    if (result == NOTIFY_STATUS_OK && (flags & NOTIFY_REUSE) == 0) {
        darwin_fd_created_at(*fd);
    }
    return result;
}
DARWIN_SHIM(notify_register_file_descriptor)

// MARK: - Distributed notifications

typedef void (*distributed_handler)(const void *bytes, size_t length);

typedef struct {
    int server;
    distributed_handler handler;
} distributed_listener;

static bool distributed_path(const char *name, char path[PATH_MAX]) {
    const char *directory = darwin_runtime.registry->socket_dir;
    return snprintf(path, PATH_MAX, "%s/notify/%s", *directory ? directory : darwin_runtime.run_path, name) < PATH_MAX;
}

static int distributed_socket(const char *name, bool listening) {
    char socket[NAME_MAX + 8];
    snprintf(socket, sizeof(socket), "notify/%s", name);
    return ipc_socket(&darwin_runtime, socket, listening);
}

static void *distributed_main(void *context) {
    distributed_listener listener = *(distributed_listener *)context;
    process_free(context);
    for (;;) {
        int client = ipc_accept(listener.server);
        if (client < 0) {
            if (errno == EBADF || errno == EINVAL) {
                break;
            }
            continue;
        }
        size_t capacity = 4096;
        size_t length = 0;
        uint8_t *data = process_malloc(capacity);
        while (data != nullptr) {
            if (length == capacity) {
                capacity *= 2;
                data = process_reallocf(data, capacity);
                continue;
            }
            ssize_t count = read(client, data + length, capacity - length);
            if (count < 0 && errno == EINTR) {
                continue;
            }
            if (count <= 0) {
                break;
            }
            length += (size_t)count;
        }
        close(client);
        if (data != nullptr && length > 0) {
            listener.handler(data, length);
        }
        process_free(data);
    }
    close(listener.server);
    return nullptr;
}

static void distributed_listen(distributed_handler handler) {
    DARWIN_HOST_BYPASS;
    static _Atomic pid_t listening_pid;
    pid_t self = getpid();
    if (atomic_exchange(&listening_pid, self) == self) {
        return;
    }
    char path[PATH_MAX];
    if (!distributed_path("", path) || (mkdir(path, 0700) != 0 && errno != EEXIST)) {
        return;
    }
    char name[16];
    snprintf(name, sizeof(name), "%d", self);
    distributed_path(name, path);
    unlink(path);
    int server = distributed_socket(name, true);
    if (server < 0) {
        return;
    }
    distributed_listener *listener = process_malloc(sizeof(*listener));
    *listener = (distributed_listener){.server = server, .handler = handler};
    pthread_t thread;
    if (pthread_create(&thread, nullptr, distributed_main, listener) == 0) {
        pthread_detach(thread);
    } else {
        process_free(listener);
        close(server);
    }
}
DARWIN_SHIM_AS(swipterm_distributed_listen, distributed_listen)

static void distributed_post(const void *bytes, size_t length) {
    DARWIN_HOST_BYPASS;
    char path[PATH_MAX];
    if (bytes == nullptr || length == 0 || !distributed_path("", path)) {
        return;
    }
    int fd = darwin_fd_private(open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (fd < 0) {
        return;
    }
    DIR *listing = fdopendir(fd);
    if (listing == nullptr) {
        close(fd);
        return;
    }
    for (struct dirent *entry = readdir(listing); entry != nullptr; entry = readdir(listing)) {
        if (entry->d_name[0] == '.') {
            continue;
        }
        int client = distributed_socket(entry->d_name, false);
        if (client >= 0) {
            darwin_write_all(client, bytes, length);
            close(client);
        } else if ((errno == ECONNREFUSED || errno == ENOENT) && distributed_path(entry->d_name, path)) {
            unlink(path);
        }
    }
    closedir(listing);
}
DARWIN_SHIM_AS(swipterm_distributed_post, distributed_post)
