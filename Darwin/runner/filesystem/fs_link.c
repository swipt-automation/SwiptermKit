#include "shared/fs_client.h"

#include "shared/files.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

extern int __pthread_chdir(const char *path);
extern int __pthread_fchdir(int fd);

static int read_all(int fd, void *buf, size_t len) {
    uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = (read)(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -errno;
        }
        if (n == 0) {
            return -ECONNRESET;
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
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return -errno;
    }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &(int){1}, sizeof(int));
    if (__pthread_chdir(run_path) != 0) {
        int err = errno;
        (close)(fd);
        return -err;
    }
    int rc = connect(fd, (struct sockaddr *)&addr, addr.sun_len);
    int err = errno;
    __pthread_fchdir(-1);
    if (rc != 0) {
        (close)(fd);
        return -err;
    }
    return fd;
}

static int recv_hello(int sock, fs_hello_rsp *rsp, int *fds, size_t expected_fds) {
    struct iovec iov = {rsp, sizeof(*rsp)};
    _Alignas(struct cmsghdr) char cbuf[CMSG_SPACE(8 * sizeof(int))];
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cbuf)};
    ssize_t n;
    do {
        n = recvmsg(sock, &msg, 0);
    } while (n < 0 && errno == EINTR);
    if (n <= 0) {
        return n == 0 ? -ECONNRESET : -errno;
    }
    size_t got_fds = 0;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c != nullptr; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) {
            continue;
        }
        size_t count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        const int *in = (const int *)CMSG_DATA(c);
        for (size_t i = 0; i < count; ++i) {
            if (got_fds < expected_fds) {
                fds[got_fds++] = in[i];
            } else {
                (close)(in[i]);
            }
        }
    }
    if ((size_t)n < sizeof(*rsp)) {
        int err = read_all(sock, (uint8_t *)rsp + n, sizeof(*rsp) - (size_t)n);
        if (err < 0) {
            for (size_t i = 0; i < got_fds; ++i) {
                (close)(fds[i]);
            }
            return err;
        }
    }
    if (rsp->error != 0) {
        for (size_t i = 0; i < got_fds; ++i) {
            (close)(fds[i]);
        }
        return -rsp->error;
    }
    if (got_fds != expected_fds) {
        for (size_t i = 0; i < got_fds; ++i) {
            (close)(fds[i]);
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
    int fds[5] = {-1, -1, -1, -1, -1};
    if (err == 0) {
        err = recv_hello(sock, &rsp, fds, mapped ? 2 : 5);
    }
    if (err != 0) {
        (close)(sock);
        return err;
    }
    link->doorbell_fd = sock;
    link->vnode_fd = fds[1];
    link->ring_size = rsp.ring_size;
    void *ring = mmap(nullptr, rsp.ring_size, PROT_READ | PROT_WRITE, MAP_SHARED, fds[0], 0);
    err = ring == MAP_FAILED ? -errno : 0;
    link->ring = err == 0 ? ring : nullptr;
    (close)(fds[0]);
    if (!mapped) {
        link->image_fd = fds[3];
        link->shm_size = rsp.shm_size;
        void *shm = mmap(nullptr, rsp.shm_size, PROT_READ, MAP_SHARED, fds[2], 0);
        void *offsets = shm == MAP_FAILED
                            ? MAP_FAILED
                            : mmap(nullptr, FS_OFFSETS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fds[4], 0);
        if (offsets == MAP_FAILED) {
            err = err ?: -errno;
        } else {
            link->shm = shm;
            link->offsets = offsets;
        }
        (close)(fds[2]);
        (close)(fds[4]);
    }
    return err;
}
