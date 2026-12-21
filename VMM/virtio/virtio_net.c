#include "virtio_internal.h"
#include "../host/network.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum {
    VIRTIO_NET_S_LINK_UP = 1,
    VIRTIO_NET_VQ_RX = 0,
    VIRTIO_NET_VQ_TX = 1,
    VIRTIO_NET_QUEUE_SIZE = 1024,
    VIRTIO_NET_MAX_IOV = 64,
    VIRTIO_NET_MAX_MRG_BUFS = 64,
    VIRTIO_NET_NUM_BUFFERS_OFFSET = 10,
};

typedef struct __attribute__((packed)) virtio_net_config {
    uint8_t mac[6];
    uint16_t status;
    uint16_t max_virtqueue_pairs;
    uint16_t mtu;
} virtio_net_config_t;

typedef struct virtio_net_rx_buf {
    uint16_t head;
    size_t iov_offset;
    size_t iov_count;
    size_t capacity;
} virtio_net_rx_buf_t;

typedef struct virtio_net {
    virtio_dev_t *dev;
    swipterm_network *network;
    virtio_net_config_t config;

    pthread_mutex_t tx_lock;
    virtio_iov_t tx_iov[VIRTIO_NET_MAX_IOV];

    pthread_mutex_t rx_lock;
    virtio_net_rx_buf_t rx_bufs[VIRTIO_NET_MAX_MRG_BUFS];
    virtio_iov_t rx_iov[VIRTIO_NET_QUEUE_SIZE];
} virtio_net_t;

static size_t src_iov_total(const struct iovec *iov, size_t count) {
    size_t total = 0;
    for (size_t i = 0; i < count; i++) {
        total += iov[i].iov_len;
    }
    return total;
}

static void src_iov_copy_out(const struct iovec *iov, size_t count, void *dst, size_t len) {
    uint8_t *out = dst;
    size_t copied = 0;
    for (size_t i = 0; i < count && copied < len; i++) {
        size_t take = iov[i].iov_len;
        if (take > len - copied) {
            take = len - copied;
        }
        memcpy(out + copied, iov[i].iov_base, take);
        copied += take;
    }
}

static size_t virtio_iov_write_from_iov(const virtio_iov_t *dst, size_t dst_cnt, size_t dst_skip,
                                        const struct iovec *src, size_t src_cnt, size_t src_skip,
                                        size_t len) {
    size_t copied = 0;
    size_t di = 0;
    size_t si = 0;
    size_t doff = 0;
    size_t soff = 0;
    while (di < dst_cnt) {
        if (!dst[di].write) {
            di++;
            continue;
        }
        if (dst_skip < dst[di].len) {
            doff = dst_skip;
            break;
        }
        dst_skip -= dst[di].len;
        di++;
    }
    while (si < src_cnt) {
        if (src_skip < src[si].iov_len) {
            soff = src_skip;
            break;
        }
        src_skip -= src[si].iov_len;
        si++;
    }
    while (copied < len && di < dst_cnt && si < src_cnt) {
        if (!dst[di].write || doff >= dst[di].len) {
            di++;
            doff = 0;
            continue;
        }
        if (soff >= src[si].iov_len) {
            si++;
            soff = 0;
            continue;
        }
        size_t drem = dst[di].len - doff;
        size_t srem = src[si].iov_len - soff;
        size_t take = len - copied;
        if (drem < take) {
            take = drem;
        }
        if (srem < take) {
            take = srem;
        }
        memcpy((uint8_t *)dst[di].base + doff, (const uint8_t *)src[si].iov_base + soff, take);
        doff += take;
        soff += take;
        copied += take;
    }
    return copied;
}

size_t virtio_net_pop_tx(virtio_dev_t *dev, uint8_t *arena, size_t capacity, uint32_t *lengths,
                         size_t max_frames, bool *drained_out) {
    virtio_net_t *net = dev->priv;
    virtqueue_t *vq = &dev->queues[VIRTIO_NET_VQ_TX];
    pthread_mutex_lock(&net->tx_lock);
    if (!virtqueue_active(dev, vq)) {
        swipterm_network_arm(net->network, SWIPTERM_NETWORK_WAKE_TX);
        pthread_mutex_unlock(&net->tx_lock);
        *drained_out = true;
        return 0;
    }
    uint16_t old_used = vq->used_idx;
    size_t count = 0;
    size_t offset = 0;
    bool drained = false;
    while (count < max_frames && capacity - offset >= SWIPTERM_NETWORK_MAX_FRAME) {
        uint16_t head = 0;
        size_t iov_count = 0;
        int popped = virtqueue_pop(dev, vq, net->tx_iov, VIRTIO_NET_MAX_IOV, &head, &iov_count);
        if (popped == 0) {
            swipterm_network_arm(net->network, SWIPTERM_NETWORK_WAKE_TX);
            popped = virtqueue_pop(dev, vq, net->tx_iov, VIRTIO_NET_MAX_IOV, &head, &iov_count);
        }
        if (popped <= 0) {
            drained = true;
            break;
        }
        size_t length = virtio_iov_total(net->tx_iov, iov_count, false);
        if (length > SWIPTERM_NETWORK_HEADER_SIZE && length <= SWIPTERM_NETWORK_MAX_FRAME) {
            virtio_iov_read(net->tx_iov, iov_count, 0, arena + offset, length);
            lengths[count++] = (uint32_t)length;
            offset += length;
        }
        virtqueue_stage(dev, vq, head, 0);
    }
    if (vq->used_idx != old_used) {
        virtqueue_flush(dev, vq);
        if (virtqueue_should_notify(dev, vq, old_used)) {
            virtio_raise_irq(dev, VIRTIO_MMIO_INT_VRING);
        }
    }
    pthread_mutex_unlock(&net->tx_lock);
    *drained_out = drained;
    return count;
}

static int net_pop_rx(virtio_net_t *net, virtio_iov_t *iov, size_t max_iov, uint16_t *head, size_t *iov_count) {
    virtio_dev_t *dev = net->dev;
    virtqueue_t *vq = &dev->queues[VIRTIO_NET_VQ_RX];
    int popped = virtqueue_pop(dev, vq, iov, max_iov, head, iov_count);
    if (popped == 0) {
        swipterm_network_arm(net->network, SWIPTERM_NETWORK_WAKE_RX);
        popped = virtqueue_pop(dev, vq, iov, max_iov, head, iov_count);
    }
    return popped;
}

static bool net_deliver_single_locked(virtio_net_t *net, const struct iovec *src_iov, size_t src_cnt,
                                      size_t length) {
    virtio_dev_t *dev = net->dev;
    virtqueue_t *vq = &dev->queues[VIRTIO_NET_VQ_RX];
    uint16_t saved_avail = vq->last_avail_idx;
    uint16_t head = 0;
    size_t iov_count = 0;
    int popped = net_pop_rx(net, net->rx_iov, VIRTIO_NET_QUEUE_SIZE, &head, &iov_count);
    if (popped == 0) {
        return false;
    }
    if (popped < 0) {
        return true;
    }
    if (virtio_iov_total(net->rx_iov, iov_count, true) < length) {
        virtqueue_rewind(dev, vq, saved_avail);
        return true;
    }
    virtio_iov_write_from_iov(net->rx_iov, iov_count, 0, src_iov, src_cnt, 0, length);
    virtqueue_stage(dev, vq, head, (uint32_t)length);
    return true;
}

static bool net_deliver_mergeable_locked(virtio_net_t *net, const struct iovec *src_iov, size_t src_cnt,
                                         size_t length) {
    virtio_dev_t *dev = net->dev;
    virtqueue_t *vq = &dev->queues[VIRTIO_NET_VQ_RX];
    uint16_t saved_avail = vq->last_avail_idx;
    size_t buffer_count = 0;
    size_t iov_used = 0;
    size_t capacity = 0;
    while (capacity < length && buffer_count < VIRTIO_NET_MAX_MRG_BUFS && iov_used < VIRTIO_NET_QUEUE_SIZE) {
        virtio_net_rx_buf_t *buffer = &net->rx_bufs[buffer_count];
        int popped = net_pop_rx(net, net->rx_iov + iov_used, VIRTIO_NET_QUEUE_SIZE - iov_used, &buffer->head,
                                &buffer->iov_count);
        if (popped == 0) {
            vq->last_avail_idx = saved_avail;
            return false;
        }
        if (popped < 0) {
            break;
        }
        buffer->iov_offset = iov_used;
        buffer->capacity = virtio_iov_total(net->rx_iov + iov_used, buffer->iov_count, true);
        iov_used += buffer->iov_count;
        capacity += buffer->capacity;
        buffer_count++;
    }
    if (capacity < length || buffer_count == 0 ||
        net->rx_bufs[0].capacity < SWIPTERM_NETWORK_HEADER_SIZE) {
        virtqueue_rewind(dev, vq, saved_avail);
        return true;
    }

    uint8_t header[SWIPTERM_NETWORK_HEADER_SIZE];
    src_iov_copy_out(src_iov, src_cnt, header, sizeof(header));
    header[VIRTIO_NET_NUM_BUFFERS_OFFSET] = (uint8_t)buffer_count;
    header[VIRTIO_NET_NUM_BUFFERS_OFFSET + 1] = (uint8_t)(buffer_count >> 8);

    size_t source_offset = 0;
    for (size_t i = 0; i < buffer_count; i++) {
        virtio_net_rx_buf_t *buffer = &net->rx_bufs[i];
        virtio_iov_t *iov = net->rx_iov + buffer->iov_offset;
        size_t written = 0;
        if (i == 0) {
            written = virtio_iov_write(iov, buffer->iov_count, 0, header, sizeof(header));
            source_offset = sizeof(header);
        }
        size_t chunk = buffer->capacity - written;
        if (chunk > length - source_offset) {
            chunk = length - source_offset;
        }
        written += virtio_iov_write_from_iov(iov, buffer->iov_count, written,
                                             src_iov, src_cnt, source_offset, chunk);
        source_offset += chunk;
        virtqueue_stage(dev, vq, buffer->head, (uint32_t)written);
    }
    return true;
}

size_t virtio_net_push_rx(virtio_dev_t *dev, const struct iovec *iovs, const uint32_t *iov_counts, size_t count) {
    virtio_net_t *net = dev->priv;
    virtqueue_t *vq = &dev->queues[VIRTIO_NET_VQ_RX];
    pthread_mutex_lock(&net->rx_lock);
    if (!virtqueue_active(dev, vq)) {
        pthread_mutex_unlock(&net->rx_lock);
        return count;
    }
    uint16_t old_used = vq->used_idx;
    bool mergeable = (dev->driver_features & SWIPTERM_NETWORK_F_MRG_RXBUF) != 0;
    size_t written = 0;
    for (; written < count; written++) {
        size_t iov_cnt = iov_counts[written];
        const struct iovec *frame_iovs = iovs;
        iovs += iov_cnt;
        size_t length = src_iov_total(frame_iovs, iov_cnt);
        if (length >= SWIPTERM_NETWORK_HEADER_SIZE && length <= SWIPTERM_NETWORK_MAX_FRAME) {
            bool consumed = mergeable ? net_deliver_mergeable_locked(net, frame_iovs, iov_cnt, length)
                                      : net_deliver_single_locked(net, frame_iovs, iov_cnt, length);
            if (!consumed) {
                break;
            }
        }
    }
    if (vq->used_idx != old_used) {
        virtqueue_flush(dev, vq);
        if (virtqueue_should_notify(dev, vq, old_used)) {
            virtio_raise_irq(dev, VIRTIO_MMIO_INT_VRING);
        }
    }
    pthread_mutex_unlock(&net->rx_lock);
    return written;
}

uint64_t virtio_net_features(virtio_dev_t *dev) {
    if (!(atomic_load_explicit(&dev->status, memory_order_acquire) & VIRTIO_STATUS_FEATURES_OK)) {
        return 0;
    }
    return dev->driver_features;
}

static uint64_t virtio_net_get_features(virtio_dev_t *dev) {
    (void)dev;
    return SWIPTERM_NETWORK_F_CSUM | SWIPTERM_NETWORK_F_GUEST_CSUM | SWIPTERM_NETWORK_F_MTU |
           SWIPTERM_NETWORK_F_MAC | SWIPTERM_NETWORK_F_HOST_TSO4 | SWIPTERM_NETWORK_F_HOST_TSO6 |
           SWIPTERM_NETWORK_F_HOST_USO | SWIPTERM_NETWORK_F_GUEST_TSO4 | SWIPTERM_NETWORK_F_GUEST_TSO6 |
           SWIPTERM_NETWORK_F_GUEST_USO4 | SWIPTERM_NETWORK_F_GUEST_USO6 | SWIPTERM_NETWORK_F_MRG_RXBUF |
           SWIPTERM_NETWORK_F_STATUS;
}

static void virtio_net_set_features(virtio_dev_t *dev, uint64_t features) {
    (void)features;
    virtio_net_t *net = dev->priv;
    swipterm_network_signal(net->network, SWIPTERM_NETWORK_WAKE_EVENT);
}

static uint64_t virtio_net_read_config(virtio_dev_t *dev, uint32_t offset, uint32_t size) {
    virtio_net_t *net = dev->priv;
    return virtio_config_read_buf(&net->config, sizeof(net->config), offset, size);
}

static void virtio_net_queue_notify(virtio_dev_t *dev, uint32_t queue_idx) {
    virtio_net_t *net = dev->priv;
    if (queue_idx == VIRTIO_NET_VQ_TX) {
        swipterm_network_signal(net->network, SWIPTERM_NETWORK_WAKE_TX);
    } else if (queue_idx == VIRTIO_NET_VQ_RX) {
        swipterm_network_signal(net->network, SWIPTERM_NETWORK_WAKE_RX);
    }
}

static void virtio_net_reset(virtio_dev_t *dev) {
    virtio_net_t *net = dev->priv;
    pthread_mutex_lock(&net->tx_lock);
    pthread_mutex_lock(&net->rx_lock);
    pthread_mutex_unlock(&net->rx_lock);
    pthread_mutex_unlock(&net->tx_lock);
    swipterm_network_signal(net->network, SWIPTERM_NETWORK_WAKE_RX);
    swipterm_network_signal(net->network, SWIPTERM_NETWORK_WAKE_EVENT);
}

static void virtio_net_destroy(virtio_dev_t *dev) {
    virtio_net_t *net = dev->priv;
    swipterm_network_detach_device(net->network, dev);
    swipterm_network_release(net->network);
    pthread_mutex_destroy(&net->tx_lock);
    pthread_mutex_destroy(&net->rx_lock);
    free(net);
}

static const virtio_dev_ops_t virtio_net_ops = {
    .get_features = virtio_net_get_features,
    .set_features = virtio_net_set_features,
    .read_config = virtio_net_read_config,
    .queue_notify = virtio_net_queue_notify,
    .reset = virtio_net_reset,
    .destroy = virtio_net_destroy,
};

virtio_dev_t *virtio_net_create(vmm_machine_t *vm, uint32_t slot, const uint8_t mac[6], swipterm_network *network) {
    virtio_net_t *net = calloc(1, sizeof(*net));
    if (!net) {
        return NULL;
    }
    memcpy(net->config.mac, mac, sizeof(net->config.mac));
    net->config.status = VIRTIO_NET_S_LINK_UP;
    net->config.max_virtqueue_pairs = 1;
    net->config.mtu = SWIPTERM_NETWORK_MTU;
    pthread_mutex_init(&net->tx_lock, NULL);
    pthread_mutex_init(&net->rx_lock, NULL);

    const uint32_t queue_sizes[2] = {VIRTIO_NET_QUEUE_SIZE, VIRTIO_NET_QUEUE_SIZE};
    virtio_dev_t *dev = virtio_dev_alloc(vm, slot, VIRTIO_ID_NET, 2, queue_sizes, &virtio_net_ops, net);
    if (!dev) {
        pthread_mutex_destroy(&net->tx_lock);
        pthread_mutex_destroy(&net->rx_lock);
        free(net);
        return NULL;
    }
    net->dev = dev;
    net->network = network;
    swipterm_network_retain(network);
    swipterm_network_attach_device(network, dev);
    return dev;
}
