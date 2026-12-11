#include "darwin_internal.h"

#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>

// FSEvents of CoreServices, which guests import or reach through dlopen and dlsym.

typedef const struct __FSEventStream *ConstFSEventStreamRef;
typedef struct __FSEventStream *FSEventStreamRef;
typedef void (*FSEventStreamCallback)(ConstFSEventStreamRef stream, void *info, size_t count, void *paths,
                                      const uint32_t flags[], const uint64_t ids[]);
typedef struct {
    CFIndex version;
    void *info;
    CFAllocatorRetainCallBack retain;
    CFAllocatorReleaseCallBack release;
    CFAllocatorCopyDescriptionCallBack copyDescription;
} FSEventStreamContext;
typedef FSEventStreamRef (*FSEventStreamCreateFunction)(CFAllocatorRef allocator, FSEventStreamCallback callback,
                                                        FSEventStreamContext *context, CFArrayRef paths,
                                                        uint64_t since, CFTimeInterval latency, uint32_t flags);

enum : uint32_t {
    FSEVENTS_USE_CF_TYPES = 0x1,
    FSEVENTS_USE_EXTENDED_DATA = 0x40,
};

typedef struct {
    darwin_container *container;
    FSEventStreamCallback callback;
    FSEventStreamContext context;
    bool cf_types;
} fsevents_stream;

static _Atomic(FSEventStreamCreateFunction) host_create;

static void stream_release(const void *info) {
    const fsevents_stream *stream = info;
    if (stream->context.release != nullptr) {
        stream->context.release(stream->context.info);
    }
    free((void *)stream);
}

// kFSEventStreamEventFlagUserDropped, KernelDropped, EventIdsWrapped and HistoryDone: events about the stream rather
// than a path, which the guest gets whatever their path.
#define STREAM_EVENT_FLAGS 0x1Eu

typedef struct {
    ConstFSEventStreamRef ref;
    fsevents_stream *stream;
    size_t count;
    void *paths;
    const uint32_t *flags;
    const uint64_t *ids;
} stream_events;

// Calls the guest callback with the events whose host paths the container shows, under their guest paths.
static void stream_deliver(void *raw) {
    stream_events *events = raw;
    ConstFSEventStreamRef ref = events->ref;
    fsevents_stream *stream = events->stream;
    size_t count = events->count;
    void *paths = events->paths;
    const uint32_t *flags = events->flags;
    const uint64_t *ids = events->ids;
    char (*guests)[DARWIN_PATH_MAX] = malloc(count * DARWIN_PATH_MAX);
    char **guest_paths = malloc(count * sizeof(char *));
    uint32_t *guest_flags = malloc(count * sizeof(uint32_t));
    uint64_t *guest_ids = malloc(count * sizeof(uint64_t));
    size_t kept = 0;
    for (size_t index = 0; index < count; ++index) {
        char host[PATH_MAX];
        if (stream->cf_types) {
            CFStringRef path = CFArrayGetValueAtIndex(paths, (CFIndex)index);
            if (!CFStringGetFileSystemRepresentation(path, host, sizeof(host))) {
                continue;
            }
        } else {
            strlcpy(host, ((char **)paths)[index], sizeof(host));
        }
        if (!darwin_guest_path_from_host(stream->container, host, guests[kept])) {
            if ((flags[index] & STREAM_EVENT_FLAGS) == 0) {
                continue;
            }
            guests[kept][0] = '\0';
        }
        guest_paths[kept] = guests[kept];
        guest_flags[kept] = flags[index];
        guest_ids[kept] = ids[index];
        kept++;
    }
    if (kept > 0) {
        if (stream->cf_types) {
            CFMutableArrayRef array = CFArrayCreateMutable(nullptr, (CFIndex)kept, &kCFTypeArrayCallBacks);
            for (size_t index = 0; index < kept; ++index) {
                CFStringRef path = CFStringCreateWithFileSystemRepresentation(nullptr, guest_paths[index]);
                CFArrayAppendValue(array, path);
                CFRelease(path);
            }
            stream->callback(ref, stream->context.info, kept, (void *)array, guest_flags, guest_ids);
            CFRelease(array);
        } else {
            stream->callback(ref, stream->context.info, kept, guest_paths, guest_flags, guest_ids);
        }
    }
    free(guest_ids);
    free(guest_flags);
    free(guest_paths);
    free(guests);
}

// A stream that the guest scheduled on its main queue calls back on its main thread.
static void stream_forward(ConstFSEventStreamRef ref, void *info, size_t count, void *paths, const uint32_t flags[],
                           const uint64_t ids[]) {
    stream_events events = {ref, info, count, paths, flags, ids};
    if (!darwin_dispatch_main_hop(stream_deliver, &events)) {
        stream_deliver(&events);
    }
}

// Watches the host paths behind the guest paths and reports events under guest paths.
static FSEventStreamRef shim_FSEventStreamCreate(CFAllocatorRef allocator, FSEventStreamCallback callback,
                                                 FSEventStreamContext *context, CFArrayRef paths, uint64_t since,
                                                 CFTimeInterval latency, uint32_t flags) {
    FSEventStreamCreateFunction create = atomic_load(&host_create);
    if (create == nullptr) {
        create = (FSEventStreamCreateFunction)dlsym(RTLD_DEFAULT, "FSEventStreamCreate");
        atomic_store(&host_create, create);
    }
    if (create == nullptr || (flags & FSEVENTS_USE_EXTENDED_DATA) != 0) {
        return nullptr;
    }
    darwin_process *process = darwin_process_current();
    CFIndex count = CFArrayGetCount(paths);
    CFMutableArrayRef hosts = CFArrayCreateMutable(nullptr, count, &kCFTypeArrayCallBacks);
    for (CFIndex index = 0; index < count; ++index) {
        char guest[DARWIN_PATH_MAX];
        char host[PATH_MAX];
        darwin_node node;
        if (!CFStringGetFileSystemRepresentation(CFArrayGetValueAtIndex(paths, index), guest, sizeof(guest)) ||
            !darwin_node_resolve_at(process, AT_FDCWD, guest, true, &node) || darwin_node_host_path(&node, host) != 0) {
            continue;
        }
        CFStringRef path = CFStringCreateWithFileSystemRepresentation(nullptr, host);
        CFArrayAppendValue(hosts, path);
        CFRelease(path);
    }
    fsevents_stream *stream = calloc(1, sizeof(*stream));
    stream->container = process->container;
    stream->callback = callback;
    stream->cf_types = (flags & FSEVENTS_USE_CF_TYPES) != 0;
    if (context != nullptr) {
        stream->context = *context;
        if (context->retain != nullptr) {
            stream->context.info = (void *)context->retain(context->info);
        }
    }
    FSEventStreamContext host_context = {.info = stream, .release = stream_release};
    FSEventStreamRef ref = create(allocator, stream_forward, &host_context, hosts, since, latency,
                                                     flags);
    CFRelease(hosts);
    if (ref == nullptr) {
        stream_release(stream);
    }
    return ref;
}

void *darwin_fsevents_symbol(void *handle, const char *name) {
    if (strcmp(name, "FSEventStreamCreate") != 0) {
        return nullptr;
    }
    FSEventStreamCreateFunction create = (FSEventStreamCreateFunction)dlsym(handle, name);
    if (create == nullptr) {
        return nullptr;
    }
    atomic_store(&host_create, create);
    return (void *)shim_FSEventStreamCreate;
}
DARWIN_OVERRIDE(nullptr, "_FSEventStreamCreate", shim_FSEventStreamCreate)
