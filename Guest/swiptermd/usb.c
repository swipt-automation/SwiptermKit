#include "swiptermd.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/netlink.h>
#include <linux/usb/ch9.h>
#include <linux/vm_sockets.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define VHCI_DEVICE "/sys/devices/platform/vhci_hcd.0"
#define VHCI_DEVPATH_PREFIX "/devices/platform/vhci_hcd."

enum {
    VHCI_STATUS_NULL = 4,
    UEVENT_BUFFER_SIZE = 8192,
    UEVENT_RECEIVE_BUFFER = 4 * 1024 * 1024,
    UEVENT_GROUP_KERNEL = 1,
    UEVENT_GROUP_UDEV = 2,
    USB_ATTACH_REPLY_MAX = 256,
    // usbfs limits the transfers of all programs together to this by default (usbfs_memory_mb).
    USB_TRANSFER_MAX = 16 * 1024 * 1024,
};

typedef struct usb_port {
    uint32_t id;
    int fd;
    bool requested;
    bool attached;
    uint32_t req_id;
    uint32_t devid;
    uint32_t speed;
    unsigned port;
    ev_node_t ev;
    struct usb_port *next;
} usb_port_t;

typedef struct usb_node {
    char *devpath;
    char *devname;
    mode_t type;
    dev_t rdev;
    struct usb_node *next;
} usb_node_t;

typedef struct uevent {
    const char *action;
    const char *devpath;
    const char *subsystem;
    const char *devtype;
    const char *devname;
    const char *devmode;
    const char *major;
    const char *minor;
    const char *ifindex;
} uevent_t;

// systemd sd-device/device-monitor-private.h: only the magic and filter hashes use network byte order.
typedef struct udev_header {
    char prefix[8];
    uint32_t magic;
    uint32_t header_size;
    uint32_t properties_off;
    uint32_t properties_len;
    uint32_t subsystem_hash;
    uint32_t devtype_hash;
    uint32_t tag_bloom_hi;
    uint32_t tag_bloom_lo;
} udev_header_t;

static const struct {
    const char *name;
    const char *probe;
} usb_drivers[] = {
    {"usbcore", "/sys/bus/usb"},
    {"usbip_core", "/sys/module/usbip_core"},
    {"vhci_hcd", VHCI_DEVICE "/attach"},
};

static usb_port_t *g_ports;
static usb_node_t *g_nodes;
static int g_uevent_fd = -1;
static int g_udev_fd = -1;
static ev_node_t g_uevent_ev;

static usb_port_t *usb_port_find(uint32_t id) {
    for (usb_port_t *p = g_ports; p; p = p->next) {
        if (p->id == id)
            return p;
    }
    return NULL;
}

static usb_port_t *usb_port_new(uint32_t id) {
    usb_port_t *p = calloc(1, sizeof(*p));
    if (!p)
        return NULL;
    p->id = id;
    p->fd = -1;
    p->next = g_ports;
    g_ports = p;
    return p;
}

static void usb_port_free(usb_port_t *port) {
    for (usb_port_t **pp = &g_ports; *pp; pp = &(*pp)->next) {
        if (*pp == port) {
            *pp = port->next;
            break;
        }
    }
    ev_del(&port->ev);
    if (port->fd >= 0)
        close(port->fd);
    free(port);
}

static void usb_reply_attach(uint32_t req_id, int32_t err, const char *const *missing, uint32_t count) {
    uint8_t buf[USB_ATTACH_REPLY_MAX];
    swiptermd_buf_w_t w = {.data = buf, .cap = sizeof(buf)};
    swiptermd_w_u32(&w, (uint32_t)err);
    swiptermd_w_strv(&w, missing, count);
    ctrl_send_frame((uint16_t)(SWIPTERMD_OP_USB_ATTACH | SWIPTERMD_OP_REPLY_FLAG), req_id, buf, (uint32_t)w.len);
}

static uint32_t usb_load_drivers(const char *missing[]) {
    size_t driver_count = sizeof(usb_drivers) / sizeof(usb_drivers[0]);
    for (size_t i = 0; i < driver_count; i++) {
        if (access(usb_drivers[i].probe, F_OK) == 0)
            continue;
        char *const argv[] = {"/sbin/modprobe", "-q", (char *)usb_drivers[i].name, NULL};
        (void)run_program(argv);
    }
    uint32_t count = 0;
    for (size_t i = 0; i < driver_count; i++) {
        if (access(usb_drivers[i].probe, F_OK) != 0)
            missing[count++] = usb_drivers[i].name;
    }
    return count;
}

static usb_node_t *usb_node_find(const char *devpath) {
    for (usb_node_t *n = g_nodes; n; n = n->next) {
        if (strcmp(n->devpath, devpath) == 0)
            return n;
    }
    return NULL;
}

static void usb_node_drop(usb_node_t *node) {
    for (usb_node_t **pp = &g_nodes; *pp; pp = &(*pp)->next) {
        if (*pp == node) {
            *pp = node->next;
            break;
        }
    }
    char path[PATH_MAX];
    char leaf[NAME_MAX + 1];
    snprintf(path, sizeof(path), "/dev/%s", node->devname);
    int parent = fs_open_parent(path, leaf, sizeof(leaf));
    if (parent >= 0) {
        struct stat st;
        if (fstatat(parent, leaf, &st, AT_SYMLINK_NOFOLLOW) == 0 && (st.st_mode & S_IFMT) == node->type &&
            st.st_rdev == node->rdev)
            (void)unlinkat(parent, leaf, 0);
        close(parent);
    }
    for (char *slash = strrchr(path, '/'); slash > path + 4; slash = strrchr(path, '/')) {
        *slash = '\0';
        parent = fs_open_parent(path, leaf, sizeof(leaf));
        if (parent < 0)
            break;
        int rc = unlinkat(parent, leaf, AT_REMOVEDIR);
        close(parent);
        if (rc < 0)
            break;
    }
    device_revoke(node->type, major(node->rdev), minor(node->rdev));
    free(node->devpath);
    free(node->devname);
    free(node);
}

static int usb_node_create(const char *devname, mode_t type, dev_t rdev, mode_t perm) {
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "/dev/%s", devname) >= (int)sizeof(path))
        return -ENAMETOOLONG;
    char *slash = strrchr(path, '/');
    if (slash > path + 4) {
        *slash = '\0';
        int rc = fs_mkdir_p_jailed(path, 0755);
        *slash = '/';
        if (rc < 0)
            return rc;
    }
    char leaf[NAME_MAX + 1];
    int parent = fs_open_parent(path, leaf, sizeof(leaf));
    if (parent < 0)
        return parent;
    int rc = device_permit(type, major(rdev), minor(rdev));
    if (rc == 0) {
        struct stat st;
        bool exists = fstatat(parent, leaf, &st, AT_SYMLINK_NOFOLLOW) == 0;
        if (!exists || (st.st_mode & S_IFMT) != type || st.st_rdev != rdev) {
            if (exists && !S_ISDIR(st.st_mode))
                (void)unlinkat(parent, leaf, 0);
            rc = mknodat(parent, leaf, type | perm, rdev) < 0 ? -errno : 0;
            if (rc < 0)
                device_revoke(type, major(rdev), minor(rdev));
        }
    }
    close(parent);
    return rc;
}

static void usb_node_add(const uevent_t *ev) {
    mode_t type = ev->subsystem && strcmp(ev->subsystem, "block") == 0 ? S_IFBLK : S_IFCHR;
    dev_t rdev = makedev(strtoul(ev->major, NULL, 10), strtoul(ev->minor, NULL, 10));
    usb_node_t *existing = usb_node_find(ev->devpath);
    if (existing) {
        if (existing->type == type && existing->rdev == rdev && strcmp(existing->devname, ev->devname) == 0)
            return;
        usb_node_drop(existing);
    }
    mode_t perm = ev->devmode ? (mode_t)strtoul(ev->devmode, NULL, 8) & 07777 : S_ISBLK(type) ? 0660 : 0666;
    usb_node_t *node = calloc(1, sizeof(*node));
    if (!node)
        return;
    node->devpath = strdup(ev->devpath);
    node->devname = strdup(ev->devname);
    node->type = type;
    node->rdev = rdev;
    int rc = node->devpath && node->devname ? usb_node_create(ev->devname, type, rdev, perm) : -ENOMEM;
    if (rc < 0) {
        console_log("swiptermd: create /dev/%s failed: %s\n", ev->devname, strerror(-rc));
        free(node->devpath);
        free(node->devname);
        free(node);
        return;
    }
    node->next = g_nodes;
    g_nodes = node;
}

static bool usb_uevent_apply(const uevent_t *ev) {
    if (!ev->action || !ev->subsystem || !ev->devpath ||
        strncmp(ev->devpath, VHCI_DEVPATH_PREFIX, strlen(VHCI_DEVPATH_PREFIX)) != 0)
        return false;
    bool add = strcmp(ev->action, "add") == 0;
    if (strcmp(ev->subsystem, "net") == 0) {
        if (add && ev->ifindex) {
            int rc = network_adopt_link((unsigned)strtoul(ev->ifindex, NULL, 10));
            if (rc < 0)
                boot_err_log("move a USB network interface into the container", rc);
        }
        return false;
    }
    if (strcmp(ev->action, "remove") == 0) {
        usb_node_t *node = usb_node_find(ev->devpath);
        if (node)
            usb_node_drop(node);
        return true;
    }
    if (ev->devname && ev->major && ev->minor && (add || strcmp(ev->action, "change") == 0))
        usb_node_add(ev);
    if (!ev->devname)
        return true;
    usb_node_t *node = usb_node_find(ev->devpath);
    return node && strcmp(node->devname, ev->devname) == 0;
}

static void uevent_set_field(uevent_t *ev, const char *entry) {
    static const struct {
        const char *key;
        size_t offset;
    } keys[] = {
        {"ACTION=", offsetof(uevent_t, action)},       {"DEVPATH=", offsetof(uevent_t, devpath)},
        {"SUBSYSTEM=", offsetof(uevent_t, subsystem)}, {"DEVNAME=", offsetof(uevent_t, devname)},
        {"DEVTYPE=", offsetof(uevent_t, devtype)},     {"DEVMODE=", offsetof(uevent_t, devmode)},
        {"MAJOR=", offsetof(uevent_t, major)},         {"MINOR=", offsetof(uevent_t, minor)},
        {"IFINDEX=", offsetof(uevent_t, ifindex)},
    };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        size_t len = strlen(keys[i].key);
        if (strncmp(entry, keys[i].key, len) == 0) {
            *(const char **)((char *)ev + keys[i].offset) = entry + len;
            return;
        }
    }
}

// sd-device socket filters match MurmurHash2 with seed zero.
static uint32_t udev_hash(const char *name) {
    const uint32_t m = 0x5bd1e995;
    size_t len = strlen(name);
    uint32_t hash = (uint32_t)len;
    while (len >= 4) {
        uint32_t word;
        memcpy(&word, name, sizeof(word));
        word *= m;
        word ^= word >> 24;
        hash = (hash * m) ^ (word * m);
        name += 4;
        len -= 4;
    }
    if (len) {
        uint32_t tail = 0;
        memcpy(&tail, name, len);
        hash = (hash ^ tail) * m;
    }
    hash = (hash ^ (hash >> 13)) * m;
    return hash ^ (hash >> 15);
}

static bool guest_udev_active(void) {
    int control = fs_open_in_root("run/udev/control", O_PATH, 0);
    if (control < 0)
        return false;
    struct stat st;
    bool socket = fstat(control, &st) == 0 && S_ISSOCK(st.st_mode);
    close(control);
    if (!socket)
        return false;

    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/net/netlink", (int)g_daemon.container_init_pid);
    FILE *netlink = fopen(path, "re");
    if (!netlink)
        return false;
    bool active = false;
    char line[256];
    while (fgets(line, sizeof(line), netlink)) {
        unsigned protocol, port, groups;
        if (sscanf(line, "%*s %u %u %x", &protocol, &port, &groups) == 3 &&
            protocol == NETLINK_KOBJECT_UEVENT && port && (groups & UEVENT_GROUP_KERNEL)) {
            active = true;
            break;
        }
    }
    fclose(netlink);
    return active;
}

static void usb_udev_notify(const uevent_t *ev, char *properties, size_t len) {
    if (g_udev_fd < 0 || guest_udev_active())
        return;
    udev_header_t header = {
        .prefix = "libudev",
        .magic = htonl(0xfeedcafe),
        .header_size = sizeof(header),
        .properties_off = sizeof(header),
        .properties_len = (uint32_t)len,
        .subsystem_hash = htonl(udev_hash(ev->subsystem)),
        .devtype_hash = ev->devtype ? htonl(udev_hash(ev->devtype)) : 0,
    };
    struct sockaddr_nl addr = {.nl_family = AF_NETLINK, .nl_groups = UEVENT_GROUP_UDEV};
    struct iovec iov[4] = {
        {.iov_base = &header, .iov_len = sizeof(header)},
        {.iov_base = properties, .iov_len = len},
    };
    struct msghdr msg = {.msg_name = &addr, .msg_namelen = sizeof(addr), .msg_iov = iov, .msg_iovlen = 2};
    if (ev->devname) {
        size_t offset = ev->devname - properties;
        iov[1].iov_len = offset;
        iov[2] = (struct iovec){.iov_base = "/dev/", .iov_len = sizeof("/dev/") - 1};
        iov[3] = (struct iovec){.iov_base = properties + offset, .iov_len = len - offset};
        header.properties_len += iov[2].iov_len;
        msg.msg_iovlen = 4;
    }
    if (sendmsg(g_udev_fd, &msg, 0) < 0 && errno != ECONNREFUSED)
        boot_err_log("broadcast USB device event", -errno);
}

static void usb_scan_uevent(const char *path) {
    char file[PATH_MAX];
    snprintf(file, sizeof(file), "%s/uevent", path);
    int fd = open(file, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return;
    char data[UEVENT_BUFFER_SIZE];
    ssize_t n = read(fd, data, sizeof(data) - 1);
    close(fd);
    if (n <= 0)
        return;
    data[n] = '\0';
    uevent_t ev = {0};
    char *save = NULL;
    for (char *line = strtok_r(data, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
        uevent_set_field(&ev, line);
    char subsystem[PATH_MAX];
    snprintf(file, sizeof(file), "%s/subsystem", path);
    ssize_t target = readlink(file, subsystem, sizeof(subsystem) - 1);
    if (target > 0) {
        subsystem[target] = '\0';
        ev.subsystem = strrchr(subsystem, '/') + 1;
    }
    ev.action = "add";
    ev.devpath = path + strlen("/sys");
    usb_uevent_apply(&ev);
}

static void usb_scan_tree(char path[PATH_MAX], size_t len) {
    usb_scan_uevent(path);
    DIR *dir = opendir(path);
    if (!dir)
        return;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_type != DT_DIR || entry->d_name[0] == '.')
            continue;
        int added = snprintf(path + len, PATH_MAX - len, "/%s", entry->d_name);
        if (added < (int)(PATH_MAX - len))
            usb_scan_tree(path, len + (size_t)added);
        path[len] = '\0';
    }
    closedir(dir);
}

static void usb_scan(void) {
    for (usb_node_t *node = g_nodes, *next; node; node = next) {
        next = node->next;
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "/sys%s", node->devpath);
        if (access(path, F_OK) != 0)
            usb_node_drop(node);
    }
    DIR *platform = opendir("/sys/devices/platform");
    if (!platform)
        return;
    struct dirent *entry;
    while ((entry = readdir(platform)) != NULL) {
        if (strncmp(entry->d_name, "vhci_hcd.", strlen("vhci_hcd.")) != 0)
            continue;
        char path[PATH_MAX];
        int len = snprintf(path, sizeof(path), "/sys/devices/platform/%s", entry->d_name);
        if (len < (int)sizeof(path))
            usb_scan_tree(path, (size_t)len);
    }
    closedir(platform);
}

static void on_uevent(ev_node_t *node, uint32_t events) {
    (void)events;
    for (;;) {
        char buf[UEVENT_BUFFER_SIZE + 1];
        struct sockaddr_nl sender;
        struct iovec iov = {.iov_base = buf, .iov_len = UEVENT_BUFFER_SIZE};
        struct msghdr msg = {.msg_name = &sender, .msg_namelen = sizeof(sender), .msg_iov = &iov, .msg_iovlen = 1};
        ssize_t n = recvmsg(node->fd, &msg, 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == ENOBUFS) {
                usb_scan();
                continue;
            }
            return;
        }
        if (sender.nl_pid != 0 || (msg.msg_flags & MSG_TRUNC))
            continue;
        buf[n] = '\0';
        uevent_t ev = {0};
        size_t header = strlen(buf) + 1;
        for (size_t off = header; off < (size_t)n; off += strlen(buf + off) + 1)
            uevent_set_field(&ev, buf + off);
        if (usb_uevent_apply(&ev))
            usb_udev_notify(&ev, buf + header, (size_t)n - header);
    }
}

static int usb_monitor_start(void) {
    if (g_uevent_fd >= 0)
        return 0;
    int fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
    if (fd < 0)
        return -errno;
    int size = UEVENT_RECEIVE_BUFFER;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUFFORCE, &size, sizeof(size));
    struct sockaddr_nl addr = {.nl_family = AF_NETLINK, .nl_groups = UEVENT_GROUP_KERNEL};
    int rc = bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ? -errno : 0;
    if (rc == 0)
        rc = ev_add(&g_uevent_ev, fd, EPOLLIN, on_uevent, NULL);
    if (rc < 0) {
        close(fd);
        return rc;
    }
    g_uevent_fd = fd;
    g_udev_fd = guest_socket(AF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
    if (g_udev_fd < 0)
        boot_err_log("open USB device event socket", g_udev_fd);
    usb_scan();
    return 0;
}

static int usb_claim_port(usb_port_t *port) {
    bool super = port->speed >= USB_SPEED_SUPER;
    for (unsigned hc = 0;; hc++) {
        char path[PATH_MAX];
        if (hc == 0)
            snprintf(path, sizeof(path), VHCI_DEVICE "/status");
        else
            snprintf(path, sizeof(path), VHCI_DEVICE "/status.%u", hc);
        FILE *status = fopen(path, "re");
        if (!status)
            return errno == ENOENT ? -ENOSPC : -errno;
        char line[128];
        while (fgets(line, sizeof(line), status)) {
            char hub[3];
            unsigned number;
            unsigned state;
            if (sscanf(line, "%2s %u %u", hub, &number, &state) != 3 || state != VHCI_STATUS_NULL ||
                (strcmp(hub, "ss") == 0) != super)
                continue;
            char request[64];
            snprintf(request, sizeof(request), "%u %d %u %u\n", number, port->fd, port->devid, port->speed);
            int rc = write_file(AT_FDCWD, VHCI_DEVICE "/attach", request, 0, 0);
            if (rc == -EBUSY)
                continue;
            fclose(status);
            if (rc == 0)
                port->port = number;
            return rc;
        }
        fclose(status);
    }
}

static void usb_port_release(usb_port_t *port) {
    uint8_t msg[SWIPTERMD_U32_MSG_SIZE];
    swiptermd_enc_u32(msg, port->id);
    ctrl_send_frame(SWIPTERMD_OP_USB_RELEASED, 0, msg, sizeof(msg));
    usb_port_free(port);
}

static void on_usb_released(ev_node_t *node, uint32_t events) {
    (void)events;
    usb_port_release(node->ctx);
}

static void usb_attach_run(usb_port_t *port) {
    const char *missing[sizeof(usb_drivers) / sizeof(usb_drivers[0])];
    uint32_t missing_count = usb_load_drivers(missing);
    int rc = missing_count > 0 ? -ENODEV : usb_monitor_start();
    if (rc == 0)
        rc = ev_add(&port->ev, port->fd, EPOLLHUP, on_usb_released, port);
    if (rc == 0)
        rc = usb_claim_port(port);
    usb_reply_attach(port->req_id, rc, missing, missing_count);
    if (rc < 0) {
        usb_port_free(port);
        return;
    }
    port->attached = true;
}

void usb_handle_attach(uint32_t req_id, const uint8_t *body, uint32_t len) {
    uint32_t id;
    uint32_t devid;
    uint32_t speed;
    if (!swiptermd_dec_usb_attach_req(body, len, &id, &devid, &speed)) {
        usb_reply_attach(req_id, -EINVAL, NULL, 0);
        return;
    }
    usb_port_t *port = usb_port_find(id);
    if (port && port->requested) {
        usb_reply_attach(req_id, -EEXIST, NULL, 0);
        return;
    }
    if (!port && !(port = usb_port_new(id))) {
        usb_reply_attach(req_id, -ENOMEM, NULL, 0);
        return;
    }
    port->requested = true;
    port->req_id = req_id;
    port->devid = devid;
    port->speed = speed;
    if (port->fd >= 0)
        usb_attach_run(port);
}

void usb_handle_stream(int vsock_fd, uint32_t usb_id) {
    usb_port_t *port = usb_port_find(usb_id);
    if ((port && port->fd >= 0) || (!port && !(port = usb_port_new(usb_id)))) {
        close(vsock_fd);
        return;
    }
    // vhci_hcd receives whole transfers with MSG_WAITALL, which AF_VSOCK refuses for more than its buffer.
    uint64_t size = USB_TRANSFER_MAX;
    if (setsockopt(vsock_fd, AF_VSOCK, SO_VM_SOCKETS_BUFFER_MAX_SIZE, &size, sizeof(size)) < 0 ||
        setsockopt(vsock_fd, AF_VSOCK, SO_VM_SOCKETS_BUFFER_SIZE, &size, sizeof(size)) < 0)
        boot_err_log("enlarge the buffer of a USB device", -errno);
    port->fd = vsock_fd;
    if (port->requested)
        usb_attach_run(port);
}

void usb_handle_detach(uint32_t req_id, const uint8_t *body, uint32_t len) {
    uint32_t id;
    if (!swiptermd_dec_u32(body, len, &id)) {
        ctrl_send_err_reply(SWIPTERMD_OP_USB_DETACH, req_id, -EINVAL);
        return;
    }
    usb_port_t *port = usb_port_find(id);
    if (!port || !port->attached) {
        ctrl_send_err_reply(SWIPTERMD_OP_USB_DETACH, req_id, -ENOENT);
        return;
    }
    struct pollfd pfd = {.fd = port->fd};
    if (poll(&pfd, 1, 0) > 0) {
        usb_port_release(port);
        ctrl_send_err_reply(SWIPTERMD_OP_USB_DETACH, req_id, -ENOENT);
        return;
    }
    char request[16];
    snprintf(request, sizeof(request), "%u\n", port->port);
    int rc = write_file(AT_FDCWD, VHCI_DEVICE "/detach", request, 0, 0);
    ctrl_send_err_reply(SWIPTERMD_OP_USB_DETACH, req_id, rc == -EINVAL ? -ENOENT : rc);
}

void usb_shutdown(void) {
    while (g_ports)
        usb_port_free(g_ports);
    ev_del(&g_uevent_ev);
    if (g_uevent_fd >= 0) {
        close(g_uevent_fd);
        g_uevent_fd = -1;
    }
    if (g_udev_fd >= 0) {
        close(g_udev_fd);
        g_udev_fd = -1;
    }
    while (g_nodes) {
        usb_node_t *node = g_nodes;
        g_nodes = node->next;
        free(node->devpath);
        free(node->devname);
        free(node);
    }
}
