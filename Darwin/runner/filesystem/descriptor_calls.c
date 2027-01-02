#include "runner/filesystem/descriptors.h"

#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/kqueue.h"
#include "runner/filesystem/resolve.h"
#include "runner/filesystem/vfd.h"
#include "runner/kernel.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "runner/system/ports.h"
#include "shared/allocation.h"
#include "shared/copy.h"
#include "shared/credentials.h"
#include "shared/host_call.h"
#include "shared/metadata.h"
#include "shared/volume.h"
#include "shared/wait.h"

#include <errno.h>
#include <fcntl.h>
#include <os/lock.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>
#ifdef DARWIN_WORKER
#include "worker/process.h"
#include "worker/terminal.h"
#endif

bool darwin_fd_visible(int fd) {
    if (!darwin_fd_accessible(fd)) {
        errno = EBADF;
        return false;
    }
    return true;
}
DARWIN_ENTRY(darwin_fd_visible)

int darwin_fd_created(int fd) {
    return fd < 0 ? -1 : shim_result(darwin_fd_created_with(fd, nullptr));
}
DARWIN_ENTRY(darwin_fd_created)

int darwin_fd_imported(int fd) {
    return fd < 0 ? -1 : shim_result(darwin_fd_imported_with(fd, nullptr));
}
DARWIN_ENTRY(darwin_fd_imported)

int shim_close(int fd) {
    if (!darwin_fd_visible(fd)) {
        return -1;
    }
    bool listener = darwin_ports_tracked(fd);
    int result = darwin_fd_discard(fd);
    if (listener) {
        darwin_ports_update();
    }
    return shim_result(result);
}
DARWIN_CALL_CANCELABLE(close)

int shim_dup(int fd) {
    return darwin_fd_visible(fd) ? shim_result(darwin_fd_duplicate(fd, 0, 0)) : -1;
}
DARWIN_CALL(dup)

int shim_dup2(int fd, int target) {
    return darwin_fd_visible(fd) ? shim_result(darwin_fd_copy(fd, target, 0)) : -1;
}
DARWIN_CALL(dup2)

static int shim_dup3(int source, int target, int flags) {
    if (source == target || (flags & ~O_CLOEXEC)) {
        errno = EINVAL;
        return -1;
    }
    if (!darwin_fd_visible(source)) {
        return -1;
    }
    return shim_result(darwin_fd_copy(source, target, flags & O_CLOEXEC ? FD_CLOEXEC : 0));
}
DARWIN_CALL(dup3)

// MARK: - New descriptors

static int finish_fd_pair(const int pair[2], int out[2]) {
    int first = darwin_fd_created(pair[0]);
    if (first < 0) {
        HOST_CALL((close)(pair[1]));
        return -1;
    }
    int second = darwin_fd_created(pair[1]);
    if (second < 0) {
        HOST_CALL(shim_close(first));
        return -1;
    }
    if (!copyout((int[]){first, second}, out, 2 * sizeof(*out))) {
        HOST_CALL(shim_close(first));
        HOST_CALL(shim_close(second));
        return -1;
    }
    return 0;
}

int darwin_pipe(int fds[2]) {
    int pair[2];
    os_unfair_lock_lock(&darwin_kernel_locks.fd);
    int result = pipe(pair);
    os_unfair_lock_unlock(&darwin_kernel_locks.fd);
    return result == 0 ? finish_fd_pair(pair, fds) : -1;
}
DARWIN_ENTRY(darwin_pipe)

static int shim_pipe2(int fds[2], int flags) {
    if (flags & ~(O_CLOEXEC | O_NONBLOCK)) {
        errno = EINVAL;
        return -1;
    }
    int pair[2];
    os_unfair_lock_lock(&darwin_kernel_locks.fd);
    int result = pipe(pair);
    if (!result) {
        for (unsigned i = 0; i < 2; ++i) {
            if (((flags & O_CLOEXEC) && fcntl(pair[i], F_SETFD, FD_CLOEXEC) < 0) ||
                ((flags & O_NONBLOCK) && fcntl(pair[i], F_SETFL, O_NONBLOCK) < 0)) {
                HOST_CALL((close)(pair[0]));
                HOST_CALL((close)(pair[1]));
                result = -1;
                break;
            }
        }
    }
    os_unfair_lock_unlock(&darwin_kernel_locks.fd);
    return result == 0 ? finish_fd_pair(pair, fds) : -1;
}
DARWIN_CALL(pipe2)

static int shim_socket(int domain, int type, int protocol) {
    bool udp = (domain == AF_INET || domain == AF_INET6) && type == SOCK_DGRAM;
    int result = darwin_fd_created_with(HOST_CALL(socket(domain, type, protocol)), ^int(int fd) {
        darwin_udp_mark(fd, udp ? DARWIN_UDP_SOCKET : 0);
        return 0;
    });
    return shim_result(result);
}
DARWIN_CALL(socket)

int shim_socketpair(int domain, int type, int protocol, int fds[2]) {
    int pair[2];
    if (socketpair(domain, type, protocol, pair) != 0) {
        return -1;
    }
    return finish_fd_pair(pair, fds);
}
DARWIN_CALL(socketpair)

int shim_kqueue(void) {
    return shim_result(darwin_fd_created_with(HOST_CALL(kqueue()), ^int(int fd) { return darwin_kqueue_created(fd); }));
}
DARWIN_CALL(kqueue)

int shim_getrlimit(int resource, struct rlimit *limit) {
    struct rlimit current;
    int result = darwin_limit_get(resource, &current);
    return result < 0 ? shim_result(result) : copyout(&current, limit, sizeof(current)) ? 0 : -1;
}
DARWIN_CALL(getrlimit)

int shim_getdtablesize(void) {
    return darwin_fd_limit();
}
DARWIN_CALL(getdtablesize)

int shim_setrlimit(int resource, const struct rlimit *limit) {
    struct rlimit wanted;
    return copyin(limit, &wanted, sizeof(wanted)) ? shim_result(darwin_limit_set(resource, &wanted)) : -1;
}
DARWIN_CALL(setrlimit)

void shim_closefrom(int first) {
    darwin_fd_info *files;
    int count = darwin_fd_list(&files);
    for (int i = 0; i < count; ++i) {
        if (files[i].fd >= first) {
            darwin_fd_discard(files[i].fd);
        }
    }
    runtime_free(files);
    darwin_ports_start();
}
DARWIN_CALL(closefrom)

int shim_fcntl(int fd, int command, ...) {
    if (!darwin_fd_visible(fd)) {
        return -1;
    }
    va_list arguments;
    va_start(arguments, command);
    intptr_t argument = va_arg(arguments, intptr_t);
    va_end(arguments);
    if (darwin_vfd_is_virtual(fd)) {
        return shim_result(darwin_vfd_fcntl(fd, command, argument));
    }
    switch (command) {
    case F_DUPFD:
        return shim_result(darwin_fd_duplicate(fd, (int)argument, 0));
    case F_DUPFD_CLOEXEC:
        return shim_result(darwin_fd_duplicate(fd, (int)argument, FD_CLOEXEC));
    case F_DUPFD_CLOFORK:
        return shim_result(darwin_fd_duplicate(fd, (int)argument, FD_CLOFORK));
    case F_GETPATH:
    case F_GETPATH_MTMINFO:
    case F_GETPATH_NOFIRMLINK: {
        char guest[DARWIN_PATH_MAX];
#ifdef DARWIN_WORKER
        if (terminal_path(fd, guest)) {
            return copyout(guest, (char *)argument, strlen(guest) + 1) ? 0 : -1;
        }
#endif
        char host[PATH_MAX];
        if (fcntl(fd, command, host) != 0) {
            return -1;
        }
        bool mapped = HOST_CALL((int)darwin_host_path_to_guest(host, guest));
        if (!mapped && command == F_GETPATH_NOFIRMLINK) {
            char logical[PATH_MAX];
            mapped = HOST_CALL(fcntl(fd, F_GETPATH, logical)) == 0 &&
                     HOST_CALL((int)darwin_host_path_to_guest(logical, guest));
        }
        const char *path = mapped ? guest : host;
        return copyout(path, (char *)argument, strlen(path) + 1) ? 0 : -1;
    }
#ifdef DARWIN_WORKER
    case F_GETLK:
    case F_OFD_GETLK: {
        struct flock range;
        if (!copyin((const void *)argument, &range, sizeof(range)) || fcntl(fd, command, &range) != 0) {
            return -1;
        }
        if (range.l_type != F_UNLCK && range.l_pid > 0) {
            darwin_client_process_of_worker(worker_process.broker, range.l_pid, &range.l_pid);
        }
        return copyout(&range, (void *)argument, sizeof(range)) ? 0 : -1;
    }
#endif
    }
    return wait_fcntl(fd, command, (uintptr_t)argument);
}
DARWIN_CALL_CANCELABLE(fcntl)

static int describe(int fd, struct stat *info) {
    if (darwin_fd_public(fd) && darwin_vfd_is_virtual(fd)) {
        return shim_result(darwin_vfd_fstat(fd, info));
    }
    if (!darwin_fd_visible(fd) || fstat(fd, info) != 0) {
        return -1;
    }
#ifdef DARWIN_WORKER
    terminal_stat(fd, info);
#endif
    DARWIN_NODE(node);
    if (HOST_CALL((int)darwin_fd_resolve(fd, &node, true))) {
        if (node.mount->ops->host_files) {
            darwin_meta_stat(node.mount, fd, node.rel, info);
        } else {
            *info = node.host;
        }
    } else {
        const darwin_cred *cred = darwin_cred_current();
        info->st_uid = cred->uid;
        info->st_gid = cred->groups[0];
    }
    return 0;
}

int shim_fstat(int fd, struct stat *info) {
    struct stat found;
    return describe(fd, &found) == 0 && copyout(&found, info, sizeof(found)) ? 0 : -1;
}
DARWIN_CALL(fstat)
DARWIN_CALL_AS(fstat64, shim_fstat)
