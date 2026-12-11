// FSEvents streams of guests watch the host files behind their guest paths and report events under guest paths. The
// host delivers events on a queue of the stream's own; the stream passes them on to the queue the guest chose.
#include <CoreServices/CoreServices.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "swipterm.h"

#define EXPORT SWIPTERM_EXPORT

#define HOST(name)                                                                                                     \
    ({                                                                                                                 \
        static typeof(&name) function;                                                                                 \
        if (function == nullptr) {                                                                                     \
            function = (typeof(&name))dlsym(                                                                           \
                dlopen("@host/System/Library/Frameworks/CoreServices.framework/Versions/A/CoreServices", RTLD_LAZY),    \
                #name);                                                                                                \
        }                                                                                                              \
        function;                                                                                                      \
    })

typedef struct {
    FSEventStreamCallback callback;
    FSEventStreamContext context;
    bool cf_types;
    // The queue that the host delivers events on, and the one the guest chose.
    dispatch_queue_t own;
    _Atomic(dispatch_queue_t) target;
} stream;

// Events about the stream rather than a path (kFSEventStreamEventFlagUserDropped, KernelDropped, EventIdsWrapped and
// HistoryDone), which the guest gets whatever their path.
#define STREAM_EVENT_FLAGS 0x1Eu

typedef struct {
    ConstFSEventStreamRef ref;
    stream *stream;
    size_t count;
    char **paths;
    uint32_t *flags;
    uint64_t *ids;
} events;

static void stream_release(const void *info) {
    stream *own = (stream *)info;
    if (own->context.release != nullptr) {
        own->context.release(own->context.info);
    }
    dispatch_release(own->own);
    free(own);
}

static void events_free(events *batch) {
    for (size_t index = 0; index < batch->count; ++index) {
        free(batch->paths[index]);
    }
    free(batch->paths);
    free(batch->flags);
    free(batch->ids);
    FSEventStreamRelease((FSEventStreamRef)batch->ref);
    free(batch);
}

static void events_deliver(void *argument) {
    events *batch = argument;
    stream *own = batch->stream;
    if (batch->count > 0 && own->cf_types) {
        CFMutableArrayRef array = CFArrayCreateMutable(nullptr, (CFIndex)batch->count, &kCFTypeArrayCallBacks);
        for (size_t index = 0; index < batch->count; ++index) {
            CFStringRef path = CFStringCreateWithFileSystemRepresentation(nullptr, batch->paths[index]);
            CFArrayAppendValue(array, path);
            CFRelease(path);
        }
        own->callback(batch->ref, own->context.info, batch->count, (void *)array, batch->flags, batch->ids);
        CFRelease(array);
    } else if (batch->count > 0) {
        own->callback(batch->ref, own->context.info, batch->count, batch->paths, batch->flags, batch->ids);
    }
    events_free(batch);
}

// Keeps the events whose host paths the container shows, under their guest paths.
static void stream_forward(ConstFSEventStreamRef ref, void *info, size_t count, void *paths,
                           const FSEventStreamEventFlags flags[], const FSEventStreamEventId ids[]) {
    stream *own = info;
    events *batch = calloc(1, sizeof(*batch));
    batch->ref = ref;
    batch->stream = own;
    batch->paths = calloc(count, sizeof(char *));
    batch->flags = calloc(count, sizeof(uint32_t));
    batch->ids = calloc(count, sizeof(uint64_t));
    for (size_t index = 0; index < count; ++index) {
        char host[PATH_MAX], guest[PATH_MAX];
        if (own->cf_types) {
            if (!CFStringGetFileSystemRepresentation(CFArrayGetValueAtIndex(paths, (CFIndex)index), host, sizeof(host))) {
                continue;
            }
        } else {
            strlcpy(host, ((char **)paths)[index], sizeof(host));
        }
        swipterm_path_to_guest(host, guest);
        if (strcmp(host, guest) == 0) {
            if ((flags[index] & STREAM_EVENT_FLAGS) == 0) {
                continue;
            }
            guest[0] = '\0';
        }
        batch->paths[batch->count] = strdup(guest);
        batch->flags[batch->count] = flags[index];
        batch->ids[batch->count] = ids[index];
        batch->count++;
    }
    FSEventStreamRetain((FSEventStreamRef)ref);
    dispatch_queue_t target = own->target;
    if (target != nullptr) {
        dispatch_async_f(target, batch, events_deliver);
    } else {
        events_deliver(batch);
    }
}

// Streams of the process by their host streams, for the calls that name them.
static pthread_mutex_t streams_lock = PTHREAD_MUTEX_INITIALIZER;

static stream *stream_of(ConstFSEventStreamRef ref) {
    CFMutableDictionaryRef streams = (CFMutableDictionaryRef)swipterm_process_object(CFSTR("FSEvents.streams"), nullptr);
    pthread_mutex_lock(&streams_lock);
    stream *own = streams == nullptr ? nullptr : (stream *)CFDictionaryGetValue(streams, ref);
    pthread_mutex_unlock(&streams_lock);
    return own;
}

EXPORT FSEventStreamRef FSEventStreamCreate(CFAllocatorRef allocator, FSEventStreamCallback callback,
                                            FSEventStreamContext *context, CFArrayRef paths,
                                            FSEventStreamEventId since, CFTimeInterval latency,
                                            FSEventStreamCreateFlags flags) {
    // Extended data carries paths in dictionaries, which this does not rewrite.
    if ((flags & kFSEventStreamCreateFlagUseExtendedData) != 0) {
        return nullptr;
    }
    CFIndex count = CFArrayGetCount(paths);
    CFMutableArrayRef hosts = CFArrayCreateMutable(nullptr, count, &kCFTypeArrayCallBacks);
    for (CFIndex index = 0; index < count; ++index) {
        char guest[PATH_MAX], host[PATH_MAX];
        if (!CFStringGetFileSystemRepresentation(CFArrayGetValueAtIndex(paths, index), guest, sizeof(guest)) ||
            !swipterm_path_to_host(guest, host, true)) {
            continue;
        }
        CFStringRef path = CFStringCreateWithFileSystemRepresentation(nullptr, host);
        CFArrayAppendValue(hosts, path);
        CFRelease(path);
    }
    stream *own = calloc(1, sizeof(*own));
    own->callback = callback;
    own->cf_types = (flags & kFSEventStreamCreateFlagUseCFTypes) != 0;
    own->own = dispatch_queue_create("FSEvents", DISPATCH_QUEUE_SERIAL);
    if (context != nullptr) {
        own->context = *context;
        if (context->retain != nullptr) {
            own->context.info = (void *)context->retain(context->info);
        }
    }
    FSEventStreamContext host_context = {.info = own, .release = stream_release};
    FSEventStreamRef ref = HOST(FSEventStreamCreate)(allocator, stream_forward, &host_context, hosts, since, latency,
                                                     flags);
    CFRelease(hosts);
    if (ref == nullptr) {
        stream_release(own);
        return nullptr;
    }
    CFMutableDictionaryRef streams = CFDictionaryCreateMutable(nullptr, 0, nullptr, nullptr);
    CFMutableDictionaryRef kept = (CFMutableDictionaryRef)swipterm_process_object(CFSTR("FSEvents.streams"), streams);
    CFRelease(streams);
    if (kept != nullptr) {
        pthread_mutex_lock(&streams_lock);
        CFDictionarySetValue(kept, ref, own);
        pthread_mutex_unlock(&streams_lock);
    }
    return ref;
}

EXPORT void FSEventStreamSetDispatchQueue(FSEventStreamRef ref, dispatch_queue_t queue) {
    stream *own = stream_of(ref);
    if (own == nullptr) {
        HOST(FSEventStreamSetDispatchQueue)(ref, queue);
        return;
    }
    if (queue != nullptr) {
        dispatch_retain(queue);
    }
    dispatch_queue_t previous = atomic_exchange(&own->target, queue);
    if (previous != nullptr) {
        dispatch_release(previous);
    }
    HOST(FSEventStreamSetDispatchQueue)(ref, queue == nullptr ? nullptr : own->own);
}

EXPORT void FSEventStreamInvalidate(FSEventStreamRef ref) {
    HOST(FSEventStreamInvalidate)(ref);
    stream *own = stream_of(ref);
    CFMutableDictionaryRef streams = (CFMutableDictionaryRef)swipterm_process_object(CFSTR("FSEvents.streams"), nullptr);
    if (own == nullptr || streams == nullptr) {
        return;
    }
    pthread_mutex_lock(&streams_lock);
    CFDictionaryRemoveValue(streams, ref);
    pthread_mutex_unlock(&streams_lock);
    dispatch_queue_t previous = atomic_exchange(&own->target, nullptr);
    if (previous != nullptr) {
        dispatch_release(previous);
    }
}
