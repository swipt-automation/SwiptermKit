#include "runner/filesystem/host_files.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/resolve.h"
#include "runner/filesystem/vfd.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "runner/system/ports.h"
#include "shared/allocation.h"

#include <aio.h>
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#include <xpc/xpc.h>

extern int fileport_makeport(int fd, mach_port_t *port);
extern int fileport_makefd(mach_port_t port);

// MARK: - Dispatch

typedef struct {
    uintptr_t handle;
    dev_t device;
    apfs_ino_t ino;
    int fd;
} vnode_source;

static char vnode_source_key;

static void dispose_vnode_source(void *context) {
    vnode_source *watch = context;
    darwin_vfd_close_stand_in(watch->fd, watch->device, watch->ino);
    process_free(watch);
}

dispatch_source_t darwin_host_file_source_create(dispatch_source_type_t type, uintptr_t handle, uintptr_t mask,
                                                 dispatch_queue_t queue) {
    if (type == DISPATCH_SOURCE_TYPE_READ || type == DISPATCH_SOURCE_TYPE_WRITE) {
        if (darwin_vfd_is_virtual((int)handle)) {
            return nil;
        }
        return dispatch_source_create(type, handle, mask, queue);
    }
    if (type == DISPATCH_SOURCE_TYPE_VNODE && darwin_vfd_is_virtual((int)handle)) {
        dev_t device = 0;
        apfs_ino_t ino = 0;
        int stand_in_fd = darwin_vfd_open_stand_in((int)handle, &device, &ino);
        if (stand_in_fd < 0) {
            return nil;
        }
        vnode_source *watch = process_calloc(1, sizeof(*watch));
        if (watch == nullptr) {
            darwin_vfd_close_stand_in(stand_in_fd, device, ino);
            return nil;
        }
        watch->handle = handle;
        watch->device = device;
        watch->ino = ino;
        watch->fd = stand_in_fd;
        dispatch_source_t source = dispatch_source_create(type, (uintptr_t)stand_in_fd, mask, queue);
        if (source == nil) {
            dispose_vnode_source(watch);
            return nil;
        }
        dispatch_group_t holder = dispatch_group_create();
        dispatch_set_context(holder, watch);
        dispatch_set_finalizer_f(holder, dispose_vnode_source);
        objc_setAssociatedObject(source, &vnode_source_key, holder, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        return source;
    }
    return dispatch_source_create(type, handle, mask, queue);
}

bool darwin_host_file_source_handle(dispatch_source_t source, uintptr_t *handle) {
    dispatch_group_t holder = objc_getAssociatedObject(source, &vnode_source_key);
    if (holder == nil) {
        return false;
    }
    const vnode_source *watch = dispatch_get_context(holder);
    *handle = watch->handle;
    return true;
}

#ifndef DARWIN_WORKER
static dispatch_source_t shim_dispatch_source_create(dispatch_source_type_t type, uintptr_t handle, uintptr_t mask,
                                                     dispatch_queue_t queue) __attribute__((ns_returns_retained)) {
    return darwin_host_file_source_create(type, handle, mask, queue);
}
DARWIN_SHIM(dispatch_source_create)

static uintptr_t shim_dispatch_source_get_handle(dispatch_source_t source) {
    uintptr_t handle;
    return darwin_host_file_source_handle(source, &handle) ? handle : dispatch_source_get_handle(source);
}
DARWIN_SHIM(dispatch_source_get_handle)
#endif

static dispatch_io_t shim_dispatch_io_create_with_path(dispatch_io_type_t type, const char *path, int flags,
                                                       mode_t mode, dispatch_queue_t queue, void (^cleanup)(int error))
    __attribute__((ns_returns_retained)) {
    if (path[0] != '/') {
        return nil;
    }
    int fd = darwin_open_at(AT_FDCWD, path, flags | O_NONBLOCK, mode);
    if (fd < 0) {
        char missing[DARWIN_PATH_MAX];
        snprintf(missing, sizeof(missing), "%s/missing", darwin_runtime.run_path);
        return dispatch_io_create_with_path(type, missing, 0, 0, queue, cleanup);
    }
    dispatch_io_t channel = dispatch_io_create(type, fd, queue, ^(int error) {
        shim_close(fd);
        cleanup(error);
    });
    if (channel == nil) {
        shim_close(fd);
    }
    return channel;
}
DARWIN_SHIM(dispatch_io_create_with_path)

static dispatch_io_t shim_dispatch_io_create_with_path_f(dispatch_io_type_t type, const char *path, int flags,
                                                         mode_t mode, dispatch_queue_t queue, void *context,
                                                         void (*cleanup)(void *context, int error))
    __attribute__((ns_returns_retained)) {
    return shim_dispatch_io_create_with_path(type, path, flags, mode, queue, ^(int error) {
        if (cleanup != nullptr) {
            cleanup(context, error);
        }
    });
}
DARWIN_SHIM(dispatch_io_create_with_path_f)

// MARK: - Kernel & XPC descriptor handoff

static int shim_aio_read(struct aiocb *request) {
    if (request != nullptr && darwin_vfd_is_virtual(request->aio_fildes)) {
        errno = ENOTSUP;
        return -1;
    }
    return aio_read(request);
}
DARWIN_SHIM(aio_read)

static int shim_aio_write(struct aiocb *request) {
    if (request != nullptr && darwin_vfd_is_virtual(request->aio_fildes)) {
        errno = ENOTSUP;
        return -1;
    }
    return aio_write(request);
}
DARWIN_SHIM(aio_write)

static int shim_aio_readv(struct aiocb *request) {
    static int (*fn)(struct aiocb *);
    if (fn == nullptr) {
        fn = (int (*)(struct aiocb *))dlsym(RTLD_DEFAULT, "aio_readv");
    }
    if (fn == nullptr) {
        errno = ENOSYS;
        return -1;
    }
    if (request != nullptr && darwin_vfd_is_virtual(request->aio_fildes)) {
        errno = ENOTSUP;
        return -1;
    }
    return fn(request);
}
DARWIN_SHIM(aio_readv)

static int shim_aio_writev(struct aiocb *request) {
    static int (*fn)(struct aiocb *);
    if (fn == nullptr) {
        fn = (int (*)(struct aiocb *))dlsym(RTLD_DEFAULT, "aio_writev");
    }
    if (fn == nullptr) {
        errno = ENOSYS;
        return -1;
    }
    if (request != nullptr && darwin_vfd_is_virtual(request->aio_fildes)) {
        errno = ENOTSUP;
        return -1;
    }
    return fn(request);
}
DARWIN_SHIM(aio_writev)

static int shim_aio_fsync(int operation, struct aiocb *request) {
    if (request != nullptr && darwin_vfd_is_virtual(request->aio_fildes)) {
        errno = ENOTSUP;
        return -1;
    }
    return aio_fsync(operation, request);
}
DARWIN_SHIM(aio_fsync)

static int shim_lio_listio(int mode, struct aiocb *const list[], int count, struct sigevent *event) {
    for (int i = 0; list != nullptr && i < count; ++i) {
        if (list[i] != nullptr && darwin_vfd_is_virtual(list[i]->aio_fildes)) {
            errno = ENOTSUP;
            return -1;
        }
    }
    return lio_listio(mode, list, count, event);
}
DARWIN_SHIM(lio_listio)

static xpc_object_t shim_xpc_fd_create(int fd) __attribute__((ns_returns_retained)) {
    if (!darwin_vfd_is_virtual(fd)) {
        return xpc_fd_create(fd);
    }
    int carrier = darwin_vfd_send(fd);
    if (carrier < 0) {
        errno = -carrier;
        return nil;
    }
    xpc_object_t object = xpc_fd_create(carrier);
    darwin_vfd_sent(carrier, object != nil);
    return object;
}
DARWIN_SHIM(xpc_fd_create)

static void shim_xpc_array_set_fd(xpc_object_t array, size_t index, int fd) {
    if (!darwin_vfd_is_virtual(fd)) {
        xpc_array_set_fd(array, index, fd);
        return;
    }
    int carrier = darwin_vfd_send(fd);
    if (carrier < 0) {
        return;
    }
    xpc_array_set_fd(array, index, carrier);
    darwin_vfd_sent(carrier, true);
}
DARWIN_SHIM(xpc_array_set_fd)

static void shim_xpc_dictionary_set_fd(xpc_object_t dictionary, const char *key, int fd) {
    if (!darwin_vfd_is_virtual(fd)) {
        xpc_dictionary_set_fd(dictionary, key, fd);
        return;
    }
    int carrier = darwin_vfd_send(fd);
    if (carrier < 0) {
        return;
    }
    xpc_dictionary_set_fd(dictionary, key, carrier);
    darwin_vfd_sent(carrier, true);
}
DARWIN_SHIM(xpc_dictionary_set_fd)

static int import_file(int fd) {
    if (fd < 0 || darwin_vfd_is_virtual(fd)) {
        return fd;
    }
    int received = darwin_vfd_receive(fd);
    if (received == -EFTYPE) {
        fd = darwin_fd_imported(fd);
    } else {
        fd = shim_result(received);
    }
    if (fd >= 0) {
        darwin_ports_start();
    }
    return fd;
}

static int shim_xpc_fd_dup(xpc_object_t descriptor) {
    return import_file(xpc_fd_dup(descriptor));
}
DARWIN_SHIM(xpc_fd_dup)

static int shim_xpc_array_dup_fd(xpc_object_t array, size_t index) {
    return import_file(xpc_array_dup_fd(array, index));
}
DARWIN_SHIM(xpc_array_dup_fd)

static int shim_xpc_dictionary_dup_fd(xpc_object_t dictionary, const char *key) {
    return import_file(xpc_dictionary_dup_fd(dictionary, key));
}
DARWIN_SHIM(xpc_dictionary_dup_fd)

typedef xpc_object_t (*xpc_file_transfer_path_fn)(const char *, void (^)(int)) __attribute__((ns_returns_retained));

static xpc_object_t shim_xpc_file_transfer_create_with_path(const char *path, void (^callback)(int error))
    __attribute__((ns_returns_retained)) {
    static xpc_file_transfer_path_fn create_with_path;
    if (create_with_path == nullptr) {
        create_with_path = (xpc_file_transfer_path_fn)dlsym(RTLD_DEFAULT, "xpc_file_transfer_create_with_path");
    }
    if (create_with_path == nullptr) {
        return nil;
    }
    char host[PATH_MAX];
    const char *target = path;
    if (path != nullptr) {
        const char *guest = darwin_host_path_alias(path) ?: path;
        DARWIN_NODE(node);
        if (darwin_node_resolve_at(AT_FDCWD, guest, true, &node) && node.exists) {
            if (darwin_node_translate(&node, "", host)) {
                target = host;
            }
        } else {
            snprintf(host, sizeof(host), "%s/missing", darwin_runtime.run_path);
            target = host;
        }
    }
    return create_with_path(target, callback);
}
DARWIN_SHIM(xpc_file_transfer_create_with_path)

static int shim_fileport_makeport(int fd, mach_port_t *port) {
    DARWIN_HOST_BYPASS;
    if (!darwin_vfd_is_virtual(fd)) {
        return fileport_makeport(fd, port);
    }
    int carrier = darwin_vfd_send(fd);
    if (carrier < 0) {
        errno = -carrier;
        return -1;
    }
    int result = fileport_makeport(carrier, port);
    int saved = errno;
    darwin_vfd_sent(carrier, result == 0);
    errno = saved;
    return result;
}
DARWIN_SHIM(fileport_makeport)

int host_fileport_makefd(mach_port_t port) {
    DARWIN_HOST_BYPASS;
    int fd = fileport_makefd(port);
    if (fd < 0) {
        return fd;
    }
    int received = darwin_vfd_receive(fd);
    if (received == -EFTYPE) {
        return fd;
    }
    fd = shim_result(received);
    if (fd >= 0) {
        darwin_ports_start();
    }
    return fd;
}

static int shim_fileport_makefd(mach_port_t port) {
    DARWIN_HOST_BYPASS;
    return import_file(fileport_makefd(port));
}
DARWIN_SHIM(fileport_makefd)

static int shim_sendfile(int fd, int s, off_t offset, off_t *len, struct sf_hdtr *hdtr, int flags) {
    if (!darwin_vfd_is_virtual(fd)) {
        return sendfile(fd, s, offset, len, hdtr, flags);
    }
    int copy = darwin_vfd_open_copy(fd);
    if (copy < 0) {
        return shim_result(copy);
    }
    int result = sendfile(copy, s, offset, len, hdtr, flags);
    HOST_CALL(close(copy));
    return result;
}
DARWIN_SHIM(sendfile)

static void write_all_vfd(int fd, const char *data, size_t size) {
    size_t done = 0;
    while (done < size) {
        ssize_t n = darwin_vfd_write(fd, data + done, size - done);
        if (n <= 0) {
            break;
        }
        done += (size_t)n;
    }
}

static void shim_backtrace_symbols_fd(void *const *buffer, int size, int fd) {
    if (!darwin_vfd_is_virtual(fd)) {
        backtrace_symbols_fd(buffer, size, fd);
        return;
    }
    if (buffer == nullptr || size <= 0) {
        return;
    }
    char **symbols = backtrace_symbols(buffer, size);
    if (symbols != nullptr) {
        for (int i = 0; i < size; ++i) {
            if (symbols[i] != nullptr) {
                write_all_vfd(fd, symbols[i], strlen(symbols[i]));
                write_all_vfd(fd, "\n", 1);
            }
        }
        free(symbols);
        return;
    }
    for (int i = 0; i < size; ++i) {
        char line[64];
        int length = snprintf(line, sizeof(line), "%-3d ??? 0x%016lx\n", i, (unsigned long)(uintptr_t)buffer[i]);
        if (length > 0) {
            write_all_vfd(fd, line, (size_t)length < sizeof(line) ? (size_t)length : sizeof(line) - 1);
        }
    }
}
DARWIN_SHIM(backtrace_symbols_fd)
