typedef unsigned short __u16;
typedef unsigned int __u32;
typedef unsigned long long __u64;

enum {
    AF_INET = 2,
    AF_INET6 = 10,
    IPPROTO_UDP = 17,
    BPF_FUNC_get_current_pid_tgid = 14,
    BPF_FUNC_ringbuf_output = 130,
};

struct bpf_sock_addr {
    __u32 user_family;
    __u32 user_ip4;
    __u32 user_ip6[4];
    __u32 user_port;
    __u32 family;
    __u32 type;
    __u32 protocol;
};

struct bind_event {
    __u32 pid;
    __u32 tid;
    __u16 family;
    __u16 port;
};

__attribute__((section("maps"), used)) char binds;

static __u64 (*const bpf_get_current_pid_tgid)(void) = (void *)BPF_FUNC_get_current_pid_tgid;
static long (*const bpf_ringbuf_output)(void *ringbuf, void *data, __u64 size, __u64 flags) =
    (void *)BPF_FUNC_ringbuf_output;

static __attribute__((always_inline)) int udp_bind(struct bpf_sock_addr *ctx, __u16 family) {
    __u16 port = (__u16)ctx->user_port;
    if (ctx->protocol != IPPROTO_UDP || port == 0)
        return 1;
    __u64 task = bpf_get_current_pid_tgid();
    struct bind_event event = {};
    event.pid = (__u32)(task >> 32);
    event.tid = (__u32)task;
    event.family = family;
    event.port = __builtin_bswap16(port);
    bpf_ringbuf_output(&binds, &event, sizeof(event), 0);
    return 1;
}

__attribute__((section("udp_bind4"), used)) int swipterm_udp_bind4(struct bpf_sock_addr *ctx) {
    return udp_bind(ctx, AF_INET);
}

__attribute__((section("udp_bind6"), used)) int swipterm_udp_bind6(struct bpf_sock_addr *ctx) {
    return udp_bind(ctx, AF_INET6);
}
