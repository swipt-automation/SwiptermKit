#include "shared/fs_client.h"

#include "shared/files.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "shared/kernel_errno.h"

extern int __pthread_chdir(const char *path);
extern int __pthread_fchdir(int fd);

static int read_all(int fd, void *buf, size_t len) {
    uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = HOST_CALL((read)(fd, p, len));
        if (n == -EINTR) {
            continue;
        }
        if (n <= 0) {
            return n == 0 ? -ECONNRESET : (int)n;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int connect_fs_sock(const char *run_path) {
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    strlcpy(addr.sun_path, "fs.sock", sizeof(addr.sun_path));
    addr.sun_len = (uint8_t)SUN_LEN(&addr);
    int fd = HOST_CALL(socket(AF_UNIX, SOCK_STREAM, 0));
    if (fd < 0) {
        return fd;
    }
    HOST_CALL(fcntl(fd, F_SETFD, FD_CLOEXEC));
    HOST_CALL(setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &(int){1}, sizeof(int)));
    int err = HOST_CALL(__pthread_chdir(run_path));
    if (!err) {
        err = HOST_CALL(connect(fd, (struct sockaddr *)&addr, addr.sun_len));
        HOST_CALL(__pthread_fchdir(-1));
    }
    if (err) {
        HOST_CALL((close)(fd));
        return err;
    }
    return fd;
}

enum : size_t { HELLO_FDS = 5 };

static int recv_hello(int sock, bool forked, fs_hello_rsp *rsp, int fds[HELLO_FDS]) {
    struct iovec iov = {rsp, sizeof(*rsp)};
    _Alignas(struct cmsghdr) char cbuf[CMSG_SPACE(8 * sizeof(int))];
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cbuf)};
    ssize_t n;
    do {
        n = HOST_CALL(recvmsg(sock, &msg, 0));
    } while (n == -EINTR);
    if (n <= 0) {
        return n == 0 ? -ECONNRESET : (int)n;
    }
    size_t got_fds = 0;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c != nullptr; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) {
            continue;
        }
        size_t count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        const int *in = (const int *)CMSG_DATA(c);
        for (size_t i = 0; i < count; ++i) {
            if (got_fds < HELLO_FDS) {
                fds[got_fds++] = in[i];
            } else {
                HOST_CALL((close)(in[i]));
            }
        }
    }
    if ((size_t)n < sizeof(*rsp)) {
        int err = read_all(sock, (uint8_t *)rsp + n, sizeof(*rsp) - (size_t)n);
        if (err < 0) {
            for (size_t i = 0; i < got_fds; ++i) {
                HOST_CALL((close)(fds[i]));
            }
            return err;
        }
    }
    if (rsp->error != 0) {
        for (size_t i = 0; i < got_fds; ++i) {
            HOST_CALL((close)(fds[i]));
        }
        return -rsp->error;
    }
    if (got_fds != (forked ? 2 : HELLO_FDS)) {
        for (size_t i = 0; i < got_fds; ++i) {
            HOST_CALL((close)(fds[i]));
        }
        return -EPROTO;
    }
    return 0;
}

int fs_link_connect(dev_t, const char *run_path, fs_link *link) {
    int sock = connect_fs_sock(run_path);
    if (sock < 0) {
        return sock;
    }
    bool mapped = link->offsets != nullptr;
    fs_hello_req req = {
        .magic = FS_RING_MAGIC,
        .version = FS_RING_VERSION,
        .kind = mapped ? FS_HELLO_FORK : FS_HELLO_NEW,
    };
    int err = -darwin_write_all(sock, &req, sizeof(req));
    fs_hello_rsp rsp = {};
    int fds[HELLO_FDS] = {-1, -1, -1, -1, -1};
    if (err == 0) {
        err = recv_hello(sock, mapped, &rsp, fds);
    }
    if (err != 0) {
        HOST_CALL((close)(sock));
        return err;
    }
    link->doorbell_fd = sock;
    link->vnode_fd = fds[1];
    link->ring_size = rsp.ring_size;
    void *ring;
    err = HOST_CALL(
        (ring = mmap(nullptr, rsp.ring_size, PROT_READ | PROT_WRITE, MAP_SHARED, fds[0], 0)) == MAP_FAILED ? -1 : 0);
    link->ring = err == 0 ? ring : nullptr;
    HOST_CALL((close)(fds[0]));
    if (!mapped) {
        link->image_fd = fds[4];
        link->shm_size = rsp.shm_size;
        void *shm, *offsets;
        int status =
            HOST_CALL((shm = mmap(nullptr, rsp.shm_size, PROT_READ, MAP_SHARED, fds[2], 0)) == MAP_FAILED ? -1 : 0);
        if (!status) {
            status = HOST_CALL(
                (offsets = mmap(nullptr, FS_OFFSETS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fds[3], 0)) == MAP_FAILED
                    ? -1
                    : 0);
            if (!status) {
                link->shm = shm;
                link->offsets = offsets;
            } else {
                HOST_CALL(munmap(shm, rsp.shm_size));
            }
        }
        err = err ?: status;
        HOST_CALL((close)(fds[2]));
        HOST_CALL((close)(fds[3]));
    }
    return err;
}
