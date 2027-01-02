#include "control/watch.h"

#include "control/fs_volume.h"

#include <Block.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

struct darwin_watch {
    darwin_fs_volume *volume;
    uint64_t id;
    dispatch_queue_t queue;
    void (^changed)(uint32_t events);
    // Belongs to the queue.
    bool cancelled;
    // For a file of the host, which has no volume.
    dispatch_source_t source;
};

static void watch_changed(void *context, apfs_ino_t, uint32_t events) {
    darwin_watch *watch = context;
    dispatch_async(watch->queue, ^{
        if (!watch->cancelled) {
            watch->changed(events);
        }
    });
}

static bool watch_host(darwin_watch *watch, const darwin_node *node, uint32_t events) {
    darwin_at at = darwin_node_location(node);
    int fd = openat(at.fd, at.name, O_EVTONLY | O_CLOEXEC | O_NOFOLLOW_ANY);
    if (fd < 0) {
        return false;
    }
    dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_VNODE, (uintptr_t)fd, events, watch->queue);
    watch->source = source;
    dispatch_source_set_event_handler(source, ^{ watch->changed((uint32_t)dispatch_source_get_data(source)); });
    dispatch_source_set_cancel_handler(source, ^{ close(fd); });
    dispatch_activate(source);
    return true;
}

static bool watch_image(darwin_watch *watch, const darwin_node *node, uint32_t events) {
    watch->volume = node->mount->options.image;
    watch->id = darwin_fs_volume_add_watch(watch->volume, node->ino, events, watch_changed, watch);
    if (watch->id == 0) {
        errno = ENOMEM;
    }
    return watch->id != 0;
}

static void watch_free(darwin_watch *watch) {
    dispatch_release(watch->queue);
    Block_release(watch->changed);
    free(watch);
}

darwin_watch *darwin_watch_start(const darwin_node *node, uint32_t events, dispatch_queue_t queue,
                                 void (^changed)(uint32_t events)) {
    darwin_watch *watch = calloc(1, sizeof(*watch));
    if (watch == nullptr) {
        return nullptr;
    }
    watch->queue = queue;
    dispatch_retain(queue);
    watch->changed = Block_copy(changed);
    if (!(darwin_node_ops(node)->host_files ? watch_host : watch_image)(watch, node, events)) {
        int saved = errno;
        watch_free(watch);
        errno = saved;
        return nullptr;
    }
    return watch;
}

void darwin_watch_stop(darwin_watch *watch) {
    if (watch->source != nullptr) {
        dispatch_source_cancel(watch->source);
        dispatch_release(watch->source);
    } else {
        watch->cancelled = true;
        darwin_fs_volume_remove_watch(watch->volume, watch->id);
    }
    // After the events that are on the queue already.
    dispatch_async(watch->queue, ^{ watch_free(watch); });
}
