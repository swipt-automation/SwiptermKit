#include "runner/services/command.h"
#include "runner/filesystem/descriptors.h"

#include "runner/filesystem/filesystem.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/allocation.h"
#include "shared/files.h"
#include "shared/ipc.h"
#include "shared/log.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <termios.h>
#include <unistd.h>

static uint64_t generation;
static char *commands;
static size_t command_size;

int darwin_command_lookup(const char *path, bool *found) {
    pthread_mutex_lock(&darwin_locks.command);
    uint64_t current = atomic_load_explicit(&darwin_runtime.registry->command_generation, memory_order_acquire);
    if (current != generation) {
        char file[DARWIN_PATH_MAX];
        snprintf(file, sizeof(file), "%s/commands", darwin_runtime.run_path);
        void *next;
        size_t size;
        int error = darwin_map_file(file, &next, &size);
        if (error) {
            pthread_mutex_unlock(&darwin_locks.command);
            return error;
        }
        if (commands) {
            munmap(commands, command_size);
        }
        commands = next;
        command_size = size;
        generation = current;
    }
    *found = false;
    for (const char *entry = commands; *entry; entry += strlen(entry) + 1) {
        if (strcmp(entry, path) == 0) {
            *found = true;
            break;
        }
    }
    pthread_mutex_unlock(&darwin_locks.command);
    return 0;
}

static int command_connect(const char *path, char *const *argv, const int stdio[3]) {
    char cwd[DARWIN_PATH_MAX];
    if (!shim_getcwd(cwd, sizeof(cwd))) {
        return -1;
    }
    int fd = ipc_socket(&darwin_runtime, "control.sock", false);
    if (fd < 0) {
        return -1;
    }
    ipc_packet request = {.header.kind = IPC_COMMAND, .fds = (int *)stdio, .count = 3};
    ipc_add_string(&request, path);
    ipc_add_string(&request, cwd);
    ipc_add_strings(&request, argv);
    ipc_add_strings(&request, darwin_guest.envp);
    bool sent = ipc_send(fd, &request);
    int error = errno;
    process_free(request.data);
    if (!sent) {
        close(fd);
        errno = error;
        return -1;
    }
    return fd;
}
DARWIN_SHIM_AS(swipterm_command_open, command_connect)

static void command_close(int fd) {
    close(fd);
}
DARWIN_SHIM_AS(swipterm_command_close, command_close)

static bool report_size(int fd, ipc_kind kind, int error) {
    struct winsize size = {};
    if (!error && ioctl(0, TIOCGWINSZ, &size) && (kind == IPC_TERMINAL_RAW || ioctl(1, TIOCGWINSZ, &size))) {
        error = errno;
    }
    if (error && kind == IPC_TERMINAL_SIZE) {
        return true;
    }
    ipc_terminal terminal = {.error = error, .columns = size.ws_col, .rows = size.ws_row};
    return ipc_send(fd,
                    &(ipc_packet){.header = {.kind = kind, .size = sizeof(terminal)}, .data = (uint8_t *)&terminal});
}

[[noreturn]] void darwin_command_proxy(void) {
    int status = -1;
    int fd = -1, events = -1;
    struct termios saved;
    bool raw = false;
    for (int index = 0; index < 3; ++index) {
        DARWIN_HOST_BYPASS;
        if (fcntl(index, F_GETFD) < 0 && open("/dev/null", index ? O_WRONLY : O_RDONLY) < 0) {
            goto done;
        }
    }
    fd = command_connect(darwin_guest.path, darwin_guest.argv, (const int[]){0, 1, 2});
    if (fd < 0) {
        goto done;
    }
    events = kqueue();
    struct kevent changes[2];
    EV_SET(&changes[0], fd, EVFILT_READ, EV_ADD, 0, 0, nullptr);
    EV_SET(&changes[1], SIGWINCH, EVFILT_SIGNAL, EV_ADD, 0, 0, nullptr);
    if (events < 0) {
        goto done;
    }
    darwin_fd_unlimited_enter();
    int registered = kevent(events, changes, 2, nullptr, 0, nullptr);
    darwin_fd_unlimited_leave();
    if (registered < 0) {
        goto done;
    }
    for (;;) {
        struct kevent event;
        if (kevent(events, nullptr, 0, &event, 1, nullptr) < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (event.filter == EVFILT_SIGNAL) {
            if (!report_size(fd, IPC_TERMINAL_SIZE, 0)) {
                break;
            }
            continue;
        }
        ipc_packet packet;
        if (!ipc_receive(fd, &packet)) {
            break;
        }
        ipc_header header = packet.header;
        ipc_dispose(&packet);
        if (header.kind == IPC_TERMINAL_RAW) {
            int error = 0;
            if (!raw) {
                if (tcgetattr(0, &saved)) {
                    error = errno == ENODEV ? ENOTTY : errno;
                } else {
                    struct termios mode = saved;
                    cfmakeraw(&mode);
                    raw = tcsetattr(0, TCSANOW, &mode) == 0;
                    error = raw ? 0 : errno;
                }
            }
            if (!report_size(fd, IPC_TERMINAL_RAW, error)) {
                break;
            }
        } else if (header.kind == IPC_FINISH) {
            status = (int)header.id;
            break;
        }
    }
done:
    if (status < 0) {
        darwin_log("%s: host command: %s\n", darwin_guest.path, strerror(errno));
        status = 126;
    }
    if (raw) {
        tcsetattr(0, TCSANOW, &saved);
    }
    if (events >= 0) {
        close(events);
    }
    if (fd >= 0) {
        close(fd);
    }
    _exit(status);
}
