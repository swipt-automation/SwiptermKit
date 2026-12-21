#include "darwin_internal.h"

#include <dirent.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <notify.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static char *notification_name(const char *name) {
    char *prefixed;
    const struct timespec *boot = &darwin_runtime.registry->boot_time;
    asprintf(&prefixed, "swipterm.%lld.%ld.%s", (long long)boot->tv_sec, boot->tv_nsec, name);
    return prefixed;
}

static uint32_t shim_notify_post(const char *name) {
    char *key = notification_name(name);
    uint32_t result = notify_post(key);
    free(key);
    return result;
}
DARWIN_SHIM(notify_post)

static uint32_t shim_notify_register_check(const char *name, int *token) {
    char *key = notification_name(name);
    uint32_t result = notify_register_check(key, token);
    free(key);
    return result;
}
DARWIN_SHIM(notify_register_check)

static uint32_t shim_notify_register_dispatch(const char *name, int *token, dispatch_queue_t queue, notify_handler_t handler) {
    char *key = notification_name(name);
    uint32_t result = notify_register_dispatch(key, token, queue, handler);
    free(key);
    return result;
}
DARWIN_SHIM(notify_register_dispatch)

static uint32_t shim_notify_register_signal(const char *name, int signal, int *token) {
    char *key = notification_name(name);
    uint32_t result = notify_register_signal(key, signal, token);
    free(key);
    return result;
}
DARWIN_SHIM(notify_register_signal)

static uint32_t shim_notify_register_mach_port(const char *name, mach_port_t *port, int flags, int *token) {
    char *key = notification_name(name);
    uint32_t result = notify_register_mach_port(key, port, flags, token);
    free(key);
    return result;
}
DARWIN_SHIM(notify_register_mach_port)

static uint32_t shim_notify_register_file_descriptor(const char *name, int *fd, int flags, int *token) {
    char *key = notification_name(name);
    uint32_t result = notify_register_file_descriptor(key, fd, flags, token);
    free(key);
    return result;
}
DARWIN_SHIM(notify_register_file_descriptor)

typedef void (*distributed_handler)(const void *bytes, size_t length);

typedef struct {
    int server;
    distributed_handler handler;
} distributed_listener;

static int notify_socket(int fd) {
    if (fd < 0) {
        return -1;
    }
    int enabled = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    return darwin_fd_private(fd);
}

static bool distributed_directory(char path[PATH_MAX]) {
    return snprintf(path, PATH_MAX, "%s/notify", darwin_runtime.registry->socket_dir) < PATH_MAX;
}

static bool distributed_address(const char *name, struct sockaddr_un *address) {
    *address = (struct sockaddr_un){.sun_family = AF_UNIX};
    if (snprintf(address->sun_path, sizeof(address->sun_path), "%s/notify/%s",
                 darwin_runtime.registry->socket_dir, name) >= (int)sizeof(address->sun_path)) {
        return false;
    }
    address->sun_len = (uint8_t)SUN_LEN(address);
    return true;
}

static void *distributed_main(void *context) {
    distributed_listener *listener = context;
    int server = listener->server;
    distributed_handler handler = listener->handler;
    free(listener);
    for (;;) {
        int client = notify_socket(accept(server, nullptr, nullptr));
        if (client < 0) {
            if (errno == EBADF || errno == EINVAL) {
                break;
            }
            continue;
        }
        size_t capacity = 4096;
        size_t length = 0;
        uint8_t *data = malloc(capacity);
        while (data != nullptr) {
            if (length == capacity) {
                capacity *= 2;
                uint8_t *grown = realloc(data, capacity);
                if (grown == nullptr) {
                    free(data);
                    data = nullptr;
                    break;
                }
                data = grown;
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
            handler(data, length);
        }
        free(data);
    }
    close(server);
    return nullptr;
}

static void distributed_listen(distributed_handler handler) {
    static _Atomic pid_t listening_pid;
    pid_t self = getpid();
    pid_t previous = atomic_load_explicit(&listening_pid, memory_order_acquire);
    while (previous != self) {
        if (atomic_compare_exchange_weak_explicit(&listening_pid, &previous, self,
                                                  memory_order_acq_rel, memory_order_acquire)) {
            char directory[PATH_MAX];
            char name[32];
            struct sockaddr_un address;
            if (!distributed_directory(directory) ||
                (mkdir(directory, 0700) != 0 && errno != EEXIST) ||
                snprintf(name, sizeof(name), "%d", self) >= (int)sizeof(name) ||
                !distributed_address(name, &address)) {
                return;
            }
            int server = notify_socket(socket(AF_UNIX, SOCK_STREAM, 0));
            if (server < 0) {
                return;
            }
            unlink(address.sun_path);
            if (bind(server, (struct sockaddr *)&address, address.sun_len) != 0 || listen(server, SOMAXCONN) != 0) {
                close(server);
                return;
            }
            distributed_listener *listener = malloc(sizeof(*listener));
            *listener = (distributed_listener){.server = server, .handler = handler};
            pthread_t thread;
            if (pthread_create(&thread, nullptr, distributed_main, listener) == 0) {
                pthread_detach(thread);
            } else {
                free(listener);
                close(server);
            }
            return;
        }
    }
}
DARWIN_SHIM_AS(swipterm_distributed_listen, distributed_listen)

static void distributed_post(const void *bytes, size_t length) {
    char directory[PATH_MAX];
    if (bytes == nullptr || length == 0 || !distributed_directory(directory)) {
        return;
    }
    int dir_fd = darwin_fd_private(open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (dir_fd < 0) {
        return;
    }
    DIR *listing = fdopendir(dir_fd);
    if (listing == nullptr) {
        close(dir_fd);
        return;
    }
    for (struct dirent *entry = readdir(listing); entry != nullptr; entry = readdir(listing)) {
        struct sockaddr_un address;
        if (entry->d_name[0] == '.' || !distributed_address(entry->d_name, &address)) {
            continue;
        }
        int client = notify_socket(socket(AF_UNIX, SOCK_STREAM, 0));
        if (client < 0) {
            continue;
        }
        if (connect(client, (struct sockaddr *)&address, address.sun_len) == 0) {
            const uint8_t *cursor = bytes;
            size_t remaining = length;
            while (remaining > 0) {
                ssize_t written = write(client, cursor, remaining);
                if (written < 0 && errno == EINTR) {
                    continue;
                }
                if (written <= 0) {
                    break;
                }
                cursor += (size_t)written;
                remaining -= (size_t)written;
            }
        } else if (errno == ECONNREFUSED || errno == ENOENT) {
            unlink(address.sun_path);
        }
        close(client);
    }
    closedir(listing);
}
DARWIN_SHIM_AS(swipterm_distributed_post, distributed_post)
