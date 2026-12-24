#include "virtio_internal.h"

enum {
    SND_VQ_CONTROL = 0,
    SND_VQ_EVENT = 1,
    SND_VQ_TX = 2,
    SND_VQ_RX = 3,
    SND_VQ_COUNT = 4,
    SND_CONTROL_QUEUE_SIZE = 64,
    // Linux keeps up to 16 periods of each stream in the queue.
    SND_PCM_QUEUE_SIZE = 256,
    SND_CONTROL_MAX_IOV = 8,
    // A period of 80 ms at the highest rate in pages of 4 KiB, the header and the status.
    SND_PCM_MAX_IOV = 40,
    // Each program opens a stream of its own, and the host mixes them.
    SND_STREAMS_PER_DIRECTION = 8,
    SND_STREAM_COUNT = 2 * SND_STREAMS_PER_DIRECTION,
    SND_MAX_CHANNELS = 2,
};

enum : uint32_t {
    SND_R_PCM_INFO = 0x0100,
    SND_R_PCM_SET_PARAMS = 0x0101,
    SND_R_PCM_PREPARE = 0x0102,
    SND_R_PCM_RELEASE = 0x0103,
    SND_R_PCM_START = 0x0104,
    SND_R_PCM_STOP = 0x0105,
    SND_S_OK = 0x8000,
    SND_S_BAD_MSG = 0x8001,
    SND_S_NOT_SUPP = 0x8002,
    SND_S_IO_ERR = 0x8003,
};

static const struct {
    uint32_t bits;
    bool is_float;
} snd_formats[] = {
    [5] = {16, false},
    [17] = {32, false},
    [19] = {32, true},
};

static const uint32_t snd_rates[] = {
    [1] = 8000,  [2] = 11025, [3] = 16000, [4] = 22050,  [5] = 32000,   [6] = 44100,
    [7] = 48000, [8] = 64000, [9] = 88200, [10] = 96000, [11] = 176400, [12] = 192000,
};

typedef struct snd_config {
    uint32_t jacks;
    uint32_t streams;
    uint32_t chmaps;
    uint32_t controls;
} snd_config_t;

typedef struct snd_query_info {
    uint32_t code;
    uint32_t start_id;
    uint32_t count;
    uint32_t size;
} snd_query_info_t;

typedef struct snd_pcm_info {
    uint32_t hda_fn_nid;
    uint32_t features;
    uint64_t formats;
    uint64_t rates;
    uint8_t direction;
    uint8_t channels_min;
    uint8_t channels_max;
    uint8_t padding[5];
} snd_pcm_info_t;

typedef struct snd_pcm_set_params {
    uint32_t code;
    uint32_t stream_id;
    uint32_t buffer_bytes;
    uint32_t period_bytes;
    uint32_t features;
    uint8_t channels;
    uint8_t format;
    uint8_t rate;
    uint8_t padding;
} snd_pcm_set_params_t;

typedef struct snd_pcm_status {
    uint32_t status;
    uint32_t latency_bytes;
} snd_pcm_status_t;

typedef struct snd_message {
    uint16_t next;
    size_t size;
    size_t offset;
    size_t iov_count;
    virtio_iov_t iov[SND_PCM_MAX_IOV];
} snd_message_t;

typedef struct snd_queue {
    pthread_mutex_t lock;
    virtqueue_t *vq;
    bool captures;
    snd_message_t messages[SND_PCM_QUEUE_SIZE];
} snd_queue_t;

typedef struct snd_stream {
    // The control queue owns these.
    swipterm_audio_format format;
    swipterm_audio_stream *run;
    void *run_context;

    // The lock of the queue guards these.
    uint32_t frame_size;
    size_t message_count;
    uint16_t first_message;
    uint16_t last_message;
} snd_stream_t;

typedef struct virtio_snd {
    virtio_dev_t *dev;
    swipterm_callbacks callbacks;
    pthread_mutex_t control_lock;
    snd_stream_t streams[SND_STREAM_COUNT];
    snd_queue_t queues[2];
} virtio_snd_t;

// One run of a stream, from its start to its stop.
struct swipterm_audio_stream {
    _Atomic uint32_t references;
    pthread_mutex_t lock;
    virtio_snd_t *snd;
    uint32_t id;
};

static snd_queue_t *snd_queue_of(virtio_snd_t *snd, uint32_t stream_id) {
    return &snd->queues[stream_id / SND_STREAMS_PER_DIRECTION];
}

static void snd_message_complete(virtio_snd_t *snd, snd_queue_t *queue, uint16_t head, uint32_t code,
                                 uint32_t latency_bytes) {
    const snd_message_t *message = &queue->messages[head];
    const snd_pcm_status_t status = {.status = code, .latency_bytes = latency_bytes};
    size_t writable = virtio_iov_total(message->iov, message->iov_count, true);
    virtio_iov_write(message->iov, message->iov_count, writable - sizeof(status), &status, sizeof(status));
    virtqueue_stage(snd->dev, queue->vq, head, (uint32_t)((queue->captures ? message->offset : 0) + sizeof(status)));
}

static bool snd_queue_flush(virtio_snd_t *snd, snd_queue_t *queue, uint16_t old_used) {
    if (queue->vq->used_idx == old_used) {
        return false;
    }
    virtqueue_flush(snd->dev, queue->vq);
    return virtqueue_should_notify(snd->dev, queue->vq, old_used);
}

static void snd_queue_receive(virtio_snd_t *snd, snd_queue_t *queue) {
    pthread_mutex_lock(&queue->lock);
    uint16_t old_used = queue->vq->used_idx;
    for (;;) {
        virtio_iov_t iov[SND_PCM_MAX_IOV];
        uint16_t head = 0;
        size_t count = 0;
        if (virtqueue_pop(snd->dev, queue->vq, iov, SND_PCM_MAX_IOV, &head, &count) <= 0) {
            break;
        }
        uint32_t stream_id = 0;
        size_t readable = virtio_iov_total(iov, count, false);
        size_t writable = virtio_iov_total(iov, count, true);
        if (virtio_iov_read(iov, count, 0, &stream_id, sizeof(stream_id)) != sizeof(stream_id) ||
            writable < sizeof(snd_pcm_status_t)) {
            virtqueue_stage(snd->dev, queue->vq, head, 0);
            continue;
        }
        snd_message_t *message = &queue->messages[head];
        message->offset = 0;
        message->size = queue->captures ? writable - sizeof(snd_pcm_status_t) : readable - sizeof(stream_id);
        message->iov_count = count;
        memcpy(message->iov, iov, count * sizeof(*iov));
        if (stream_id >= SND_STREAM_COUNT || snd_queue_of(snd, stream_id) != queue || message->size == 0) {
            snd_message_complete(snd, queue, head, SND_S_BAD_MSG, 0);
            continue;
        }
        snd_stream_t *stream = &snd->streams[stream_id];
        if (stream->message_count++ == 0) {
            stream->first_message = head;
        } else {
            queue->messages[stream->last_message].next = head;
        }
        stream->last_message = head;
    }
    bool notify = snd_queue_flush(snd, queue, old_used);
    pthread_mutex_unlock(&queue->lock);
    if (notify) {
        virtio_raise_irq(snd->dev, VIRTIO_MMIO_INT_VRING);
    }
}

static void snd_stream_advance(virtio_snd_t *snd, uint32_t id, uint32_t code, uint32_t latency_bytes) {
    snd_stream_t *stream = &snd->streams[id];
    snd_queue_t *queue = snd_queue_of(snd, id);
    uint16_t head = stream->first_message;
    stream->first_message = queue->messages[head].next;
    stream->message_count--;
    snd_message_complete(snd, queue, head, code, latency_bytes);
}

static size_t snd_stream_transfer(virtio_snd_t *snd, uint32_t id, uint8_t *data, size_t length, uint32_t latency) {
    snd_stream_t *stream = &snd->streams[id];
    snd_queue_t *queue = snd_queue_of(snd, id);
    size_t transferred = 0;
    pthread_mutex_lock(&queue->lock);
    uint16_t old_used = queue->vq->used_idx;
    while (transferred < length && stream->message_count > 0) {
        snd_message_t *message = &queue->messages[stream->first_message];
        size_t count = length - transferred;
        if (count > message->size - message->offset) {
            count = message->size - message->offset;
        }
        if (queue->captures) {
            virtio_iov_write(message->iov, message->iov_count, message->offset, data + transferred, count);
        } else {
            virtio_iov_read(message->iov, message->iov_count, sizeof(uint32_t) + message->offset, data + transferred,
                            count);
        }
        transferred += count;
        message->offset += count;
        if (message->offset == message->size) {
            snd_stream_advance(snd, id, SND_S_OK, latency * stream->frame_size);
        }
    }
    bool notify = snd_queue_flush(snd, queue, old_used);
    pthread_mutex_unlock(&queue->lock);
    if (notify) {
        virtio_raise_irq(snd->dev, VIRTIO_MMIO_INT_VRING);
    }
    return transferred;
}

static void snd_stream_release(virtio_snd_t *snd, uint32_t id) {
    snd_queue_t *queue = snd_queue_of(snd, id);
    pthread_mutex_lock(&queue->lock);
    uint16_t old_used = queue->vq->used_idx;
    while (snd->streams[id].message_count > 0) {
        snd_stream_advance(snd, id, SND_S_OK, 0);
    }
    bool notify = snd_queue_flush(snd, queue, old_used);
    pthread_mutex_unlock(&queue->lock);
    if (notify) {
        virtio_raise_irq(snd->dev, VIRTIO_MMIO_INT_VRING);
    }
}

static uint32_t snd_stream_configure(virtio_snd_t *snd, uint32_t id, const snd_pcm_set_params_t *params) {
    snd_stream_t *stream = &snd->streams[id];
    if (stream->run) {
        return SND_S_BAD_MSG;
    }
    if (params->format >= sizeof(snd_formats) / sizeof(snd_formats[0]) || snd_formats[params->format].bits == 0 ||
        params->rate >= sizeof(snd_rates) / sizeof(snd_rates[0]) || snd_rates[params->rate] == 0 ||
        params->channels == 0 || params->channels > SND_MAX_CHANNELS) {
        return SND_S_NOT_SUPP;
    }
    uint32_t frame_size = params->channels * snd_formats[params->format].bits / 8;
    stream->format = (swipterm_audio_format){
        .captures = snd_queue_of(snd, id)->captures,
        .is_float = snd_formats[params->format].is_float,
        .bits_per_sample = snd_formats[params->format].bits,
        .channels = params->channels,
        .sample_rate = snd_rates[params->rate],
        .period_frames = params->period_bytes / frame_size,
    };
    snd_queue_t *queue = snd_queue_of(snd, id);
    pthread_mutex_lock(&queue->lock);
    stream->frame_size = frame_size;
    pthread_mutex_unlock(&queue->lock);
    return SND_S_OK;
}

static uint32_t snd_stream_start(virtio_snd_t *snd, uint32_t id) {
    snd_stream_t *stream = &snd->streams[id];
    if (stream->run || stream->format.channels == 0) {
        return SND_S_BAD_MSG;
    }
    swipterm_audio_stream *run = calloc(1, sizeof(*run));
    if (!run) {
        return SND_S_IO_ERR;
    }
    atomic_init(&run->references, 2);
    pthread_mutex_init(&run->lock, NULL);
    run->snd = snd;
    run->id = id;
    stream->run = run;
    stream->run_context = snd->callbacks.audio_start(snd->callbacks.context, run, &stream->format);
    return SND_S_OK;
}

static void snd_stream_stop(virtio_snd_t *snd, uint32_t id) {
    snd_stream_t *stream = &snd->streams[id];
    swipterm_audio_stream *run = stream->run;
    if (!run) {
        return;
    }
    pthread_mutex_lock(&run->lock);
    run->snd = NULL;
    pthread_mutex_unlock(&run->lock);
    snd->callbacks.audio_stop(stream->run_context);
    swipterm_audio_stream_release(run);
    stream->run = NULL;
}

size_t swipterm_audio_stream_transfer(swipterm_audio_stream *run, void *data, size_t length, uint32_t latency) {
    pthread_mutex_lock(&run->lock);
    size_t transferred = run->snd ? snd_stream_transfer(run->snd, run->id, data, length, latency) : 0;
    pthread_mutex_unlock(&run->lock);
    return transferred;
}

void swipterm_audio_stream_release(swipterm_audio_stream *run) {
    if (atomic_fetch_sub_explicit(&run->references, 1, memory_order_acq_rel) == 1) {
        pthread_mutex_destroy(&run->lock);
        free(run);
    }
}

static uint32_t snd_pcm_info_reply(const virtio_iov_t *iov, size_t count, size_t *length) {
    snd_query_info_t query;
    if (virtio_iov_read(iov, count, 0, &query, sizeof(query)) != sizeof(query) ||
        query.size < sizeof(snd_pcm_info_t) || query.start_id > SND_STREAM_COUNT ||
        query.count > SND_STREAM_COUNT - query.start_id) {
        return SND_S_BAD_MSG;
    }
    snd_pcm_info_t info = {.channels_min = 1, .channels_max = SND_MAX_CHANNELS};
    for (size_t i = 0; i < sizeof(snd_formats) / sizeof(snd_formats[0]); i++) {
        info.formats |= (uint64_t)(snd_formats[i].bits != 0) << i;
    }
    for (size_t i = 0; i < sizeof(snd_rates) / sizeof(snd_rates[0]); i++) {
        info.rates |= (uint64_t)(snd_rates[i] != 0) << i;
    }
    for (uint32_t i = 0; i < query.count; i++) {
        info.direction = (uint8_t)((query.start_id + i) / SND_STREAMS_PER_DIRECTION);
        *length += virtio_iov_write(iov, count, sizeof(uint32_t) + (size_t)i * query.size, &info, sizeof(info));
    }
    return SND_S_OK;
}

static uint32_t snd_control_handle(virtio_snd_t *snd, const virtio_iov_t *iov, size_t count, size_t *length) {
    snd_pcm_set_params_t request;
    size_t size = virtio_iov_read(iov, count, 0, &request, sizeof(request));
    if (size < sizeof(request.code)) {
        return SND_S_BAD_MSG;
    }
    if (request.code == SND_R_PCM_INFO) {
        return snd_pcm_info_reply(iov, count, length);
    }
    if (request.code < SND_R_PCM_INFO || request.code > SND_R_PCM_STOP) {
        return SND_S_NOT_SUPP;
    }
    if (size < offsetof(snd_pcm_set_params_t, buffer_bytes) || request.stream_id >= SND_STREAM_COUNT) {
        return SND_S_BAD_MSG;
    }
    switch (request.code) {
    case SND_R_PCM_SET_PARAMS:
        return size == sizeof(request) ? snd_stream_configure(snd, request.stream_id, &request) : SND_S_BAD_MSG;
    case SND_R_PCM_START:
        return snd_stream_start(snd, request.stream_id);
    case SND_R_PCM_STOP:
        snd_stream_stop(snd, request.stream_id);
        break;
    case SND_R_PCM_RELEASE:
        snd_stream_stop(snd, request.stream_id);
        snd_stream_release(snd, request.stream_id);
        break;
    }
    return SND_S_OK;
}

static void snd_control_receive(virtio_snd_t *snd) {
    virtio_dev_t *dev = snd->dev;
    virtqueue_t *vq = &dev->queues[SND_VQ_CONTROL];
    pthread_mutex_lock(&snd->control_lock);
    uint16_t old_used = vq->used_idx;
    for (;;) {
        virtio_iov_t iov[SND_CONTROL_MAX_IOV];
        uint16_t head = 0;
        size_t count = 0;
        if (virtqueue_pop(dev, vq, iov, SND_CONTROL_MAX_IOV, &head, &count) <= 0) {
            break;
        }
        size_t length = 0;
        uint32_t code = snd_control_handle(snd, iov, count, &length);
        length += virtio_iov_write(iov, count, 0, &code, sizeof(code));
        virtqueue_push(dev, vq, head, (uint32_t)length);
    }
    bool notify = vq->used_idx != old_used && virtqueue_should_notify(dev, vq, old_used);
    pthread_mutex_unlock(&snd->control_lock);
    if (notify) {
        virtio_raise_irq(dev, VIRTIO_MMIO_INT_VRING);
    }
}

static uint64_t virtio_snd_read_config(virtio_dev_t *dev, uint32_t offset, uint32_t size) {
    (void)dev;
    static const snd_config_t config = {.streams = SND_STREAM_COUNT};
    return virtio_config_read_buf(&config, sizeof(config), offset, size);
}

static void virtio_snd_queue_notify(virtio_dev_t *dev, uint32_t queue_idx) {
    virtio_snd_t *snd = dev->priv;
    switch (queue_idx) {
    case SND_VQ_CONTROL:
        snd_control_receive(snd);
        break;
    case SND_VQ_TX:
    case SND_VQ_RX:
        snd_queue_receive(snd, &snd->queues[queue_idx - SND_VQ_TX]);
        break;
    default:
        break;
    }
}

static void virtio_snd_reset(virtio_dev_t *dev) {
    virtio_snd_t *snd = dev->priv;
    pthread_mutex_lock(&snd->control_lock);
    for (uint32_t id = 0; id < SND_STREAM_COUNT; id++) {
        snd_stream_stop(snd, id);
        snd_queue_t *queue = snd_queue_of(snd, id);
        pthread_mutex_lock(&queue->lock);
        snd->streams[id] = (snd_stream_t){0};
        pthread_mutex_unlock(&queue->lock);
    }
    pthread_mutex_unlock(&snd->control_lock);
}

static void virtio_snd_destroy(virtio_dev_t *dev) {
    virtio_snd_t *snd = dev->priv;
    virtio_snd_reset(dev);
    pthread_mutex_destroy(&snd->control_lock);
    for (size_t i = 0; i < 2; i++) {
        pthread_mutex_destroy(&snd->queues[i].lock);
    }
    free(snd);
}

static const virtio_dev_ops_t virtio_snd_ops = {
    .read_config = virtio_snd_read_config,
    .queue_notify = virtio_snd_queue_notify,
    .reset = virtio_snd_reset,
    .destroy = virtio_snd_destroy,
};

virtio_dev_t *virtio_snd_create(vmm_machine_t *vm, uint32_t slot, const swipterm_callbacks *callbacks) {
    virtio_snd_t *snd = calloc(1, sizeof(*snd));
    if (!snd) {
        return NULL;
    }
    const uint32_t queue_sizes[SND_VQ_COUNT] = {
        [SND_VQ_CONTROL] = SND_CONTROL_QUEUE_SIZE,
        [SND_VQ_EVENT] = SND_CONTROL_QUEUE_SIZE,
        [SND_VQ_TX] = SND_PCM_QUEUE_SIZE,
        [SND_VQ_RX] = SND_PCM_QUEUE_SIZE,
    };
    virtio_dev_t *dev = virtio_dev_alloc(vm, slot, VIRTIO_ID_SOUND, SND_VQ_COUNT, queue_sizes, &virtio_snd_ops, snd);
    if (!dev) {
        free(snd);
        return NULL;
    }
    snd->dev = dev;
    snd->callbacks = *callbacks;
    pthread_mutex_init(&snd->control_lock, NULL);
    for (size_t i = 0; i < 2; i++) {
        pthread_mutex_init(&snd->queues[i].lock, NULL);
        snd->queues[i].vq = &dev->queues[SND_VQ_TX + i];
        snd->queues[i].captures = SND_VQ_TX + i == SND_VQ_RX;
    }
    return dev;
}
