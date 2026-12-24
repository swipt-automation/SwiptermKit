typedef unsigned char __u8;
typedef unsigned short __u16;
typedef unsigned int __u32;
typedef unsigned long long __u64;

enum {
    ETH_P_IP = 0x0800,
    ETH_P_IPV6 = 0x86dd,
    ETH_ALEN = 6,
    ETH_HLEN = 14,
    IPV4_PROTOCOL = ETH_HLEN + 9,
    IPV4_ADDRESSES = ETH_HLEN + 12,
    IPV6_NEXT_HEADER = ETH_HLEN + 6,
    IPV6_ADDRESSES = ETH_HLEN + 8,
    IPV6_HLEN = 40,
    IPPROTO_TCP = 6,
    IPPROTO_UDP = 17,
    TCP_FLAGS = 13,
    TCP_SYN = 0x02,
    TCP_ACK = 0x10,
    LOOPBACK_IFINDEX = 1,
    TCX_NEXT = -1,
    BPF_F_INGRESS = 1,
    BPF_FUNC_map_lookup_elem = 1,
    BPF_FUNC_map_update_elem = 2,
    BPF_FUNC_map_delete_elem = 3,
    BPF_FUNC_skb_store_bytes = 9,
    BPF_FUNC_redirect = 23,
    BPF_FUNC_skb_load_bytes = 26,
    BPF_FUNC_sk_lookup_tcp = 84,
    BPF_FUNC_sk_lookup_udp = 85,
    BPF_FUNC_sk_release = 86,
};

#define BPF_F_CURRENT_NETNS (-1L)
#define LOOPBACK4 __builtin_bswap32(0x7f000001U)
#define LOOPBACK4_MASK __builtin_bswap32(0xff000000U)
#define LOOPBACK4_NET __builtin_bswap32(0x7f000000U)
#define LOOPBACK6_LOW __builtin_bswap32(1U)

struct __sk_buff {
    __u32 len;
    __u32 pkt_type;
    __u32 mark;
    __u32 queue_mapping;
    __u32 protocol;
};

struct bpf_sock_tuple {
    union {
        struct {
            __u32 saddr;
            __u32 daddr;
            __u16 sport;
            __u16 dport;
        } ipv4;
        struct {
            __u32 saddr[4];
            __u32 daddr[4];
            __u16 sport;
            __u16 dport;
        } ipv6;
    };
};

struct bpf_sock;

__attribute__((section("maps"), used)) char flows;
__attribute__((section("maps"), used)) char link;

static void *(*const bpf_map_lookup_elem)(void *map, const void *key) = (void *)BPF_FUNC_map_lookup_elem;
static long (*const bpf_map_update_elem)(void *map, const void *key, const void *value, __u64 flags) =
    (void *)BPF_FUNC_map_update_elem;
static long (*const bpf_map_delete_elem)(void *map, const void *key) = (void *)BPF_FUNC_map_delete_elem;
static long (*const bpf_skb_store_bytes)(struct __sk_buff *skb, __u32 offset, const void *from, __u32 len, __u64 flags) =
    (void *)BPF_FUNC_skb_store_bytes;
static long (*const bpf_redirect)(__u32 ifindex, __u64 flags) = (void *)BPF_FUNC_redirect;
static long (*const bpf_skb_load_bytes)(const void *skb, __u32 offset, void *to, __u32 len) =
    (void *)BPF_FUNC_skb_load_bytes;
static struct bpf_sock *(*const bpf_sk_lookup_tcp)(
    void *ctx, struct bpf_sock_tuple *tuple, __u32 tuple_size, __u64 netns, __u64 flags) =
    (void *)BPF_FUNC_sk_lookup_tcp;
static struct bpf_sock *(*const bpf_sk_lookup_udp)(
    void *ctx, struct bpf_sock_tuple *tuple, __u32 tuple_size, __u64 netns, __u64 flags) =
    (void *)BPF_FUNC_sk_lookup_udp;
static long (*const bpf_sk_release)(void *sock) = (void *)BPF_FUNC_sk_release;

static __attribute__((always_inline)) int is_loopback6(const __u32 *address) {
    return address[0] == 0 && address[1] == 0 && address[2] == 0 && address[3] == LOOPBACK6_LOW;
}

static __attribute__((always_inline)) int guest_serves(struct __sk_buff *skb, struct bpf_sock_tuple *tuple,
                                                       __u32 tuple_size, __u8 protocol) {
    struct bpf_sock *sk = protocol == IPPROTO_TCP
                              ? bpf_sk_lookup_tcp(skb, tuple, tuple_size, BPF_F_CURRENT_NETNS, 0)
                              : bpf_sk_lookup_udp(skb, tuple, tuple_size, BPF_F_CURRENT_NETNS, 0);
    if (!sk)
        return 0;
    bpf_sk_release(sk);
    return 1;
}

__attribute__((section("loopback_egress"), used)) int swipterm_loopback_egress(struct __sk_buff *skb) {
    struct bpf_sock_tuple flow = {};
    // bpf_sk_lookup_tcp finds nothing for a flow in TIME_WAIT, even if its port has a listener.
    struct bpf_sock_tuple listener = {};
    __u32 tuple_size;
    __u32 transport;
    __u8 protocol;
    __u16 ports[2];
    if (skb->protocol == __builtin_bswap16(ETH_P_IP)) {
        __u8 version_ihl;
        if (bpf_skb_load_bytes(skb, IPV4_ADDRESSES, &flow.ipv4.saddr, 8) < 0 || flow.ipv4.daddr != LOOPBACK4 ||
            bpf_skb_load_bytes(skb, IPV4_PROTOCOL, &protocol, sizeof(protocol)) < 0 ||
            bpf_skb_load_bytes(skb, ETH_HLEN, &version_ihl, sizeof(version_ihl)) < 0)
            return TCX_NEXT;
        transport = ETH_HLEN + (version_ihl & 0x0f) * 4;
        tuple_size = sizeof(flow.ipv4);
    } else if (skb->protocol == __builtin_bswap16(ETH_P_IPV6)) {
        if (bpf_skb_load_bytes(skb, IPV6_ADDRESSES, flow.ipv6.saddr, 32) < 0 || !is_loopback6(flow.ipv6.daddr) ||
            bpf_skb_load_bytes(skb, IPV6_NEXT_HEADER, &protocol, sizeof(protocol)) < 0)
            return TCX_NEXT;
        transport = ETH_HLEN + IPV6_HLEN;
        tuple_size = sizeof(flow.ipv6);
    } else {
        return TCX_NEXT;
    }
    if ((protocol != IPPROTO_TCP && protocol != IPPROTO_UDP) ||
        bpf_skb_load_bytes(skb, transport, ports, sizeof(ports)) < 0)
        return TCX_NEXT;
    if (tuple_size == sizeof(flow.ipv4)) {
        flow.ipv4.sport = ports[0];
        flow.ipv4.dport = ports[1];
        listener.ipv4.daddr = flow.ipv4.daddr;
        listener.ipv4.dport = ports[1];
    } else {
        flow.ipv6.sport = ports[0];
        flow.ipv6.dport = ports[1];
        listener.ipv6.daddr[3] = LOOPBACK6_LOW;
        listener.ipv6.dport = ports[1];
    }
    if (protocol == IPPROTO_UDP) {
        if (guest_serves(skb, &flow, tuple_size, protocol))
            return TCX_NEXT;
    } else {
        __u8 flags;
        if (bpf_skb_load_bytes(skb, transport + TCP_FLAGS, &flags, sizeof(flags)) < 0)
            return TCX_NEXT;
        if ((flags & (TCP_SYN | TCP_ACK)) != TCP_SYN) {
            if (!bpf_map_lookup_elem(&flows, &flow))
                return TCX_NEXT;
        } else if (guest_serves(skb, &listener, tuple_size, protocol)) {
            bpf_map_delete_elem(&flows, &flow);
            return TCX_NEXT;
        } else {
            __u32 value = 1;
            if (bpf_map_update_elem(&flows, &flow, &value, 0) < 0)
                return TCX_NEXT;
        }
    }
    __u32 key = 0;
    __u32 *ifindex = bpf_map_lookup_elem(&link, &key);
    return ifindex ? (int)bpf_redirect(*ifindex, 0) : TCX_NEXT;
}

__attribute__((section("link_ingress"), used)) int swipterm_link_ingress(struct __sk_buff *skb) {
    if (skb->protocol == __builtin_bswap16(ETH_P_IP)) {
        __u32 addresses[2];
        if (bpf_skb_load_bytes(skb, IPV4_ADDRESSES, addresses, sizeof(addresses)) < 0 ||
            ((addresses[0] & LOOPBACK4_MASK) != LOOPBACK4_NET && (addresses[1] & LOOPBACK4_MASK) != LOOPBACK4_NET))
            return TCX_NEXT;
    } else if (skb->protocol == __builtin_bswap16(ETH_P_IPV6)) {
        __u32 addresses[8];
        if (bpf_skb_load_bytes(skb, IPV6_ADDRESSES, addresses, sizeof(addresses)) < 0 ||
            (!is_loopback6(addresses) && !is_loopback6(addresses + 4)))
            return TCX_NEXT;
    } else {
        return TCX_NEXT;
    }
    __u8 address[ETH_ALEN] = {};
    if (bpf_skb_store_bytes(skb, 0, address, sizeof(address), 0) < 0)
        return TCX_NEXT;
    return (int)bpf_redirect(LOOPBACK_IFINDEX, BPF_F_INGRESS);
}
