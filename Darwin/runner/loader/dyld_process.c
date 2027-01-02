#include "runner/loader/dyld_process.h"

#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/vfd.h"
#include "runner/loader/macho.h"
#include "runner/loader/symbols.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/allocation.h"
#include "shared/namespace.h"

#include <Block.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <uuid/uuid.h>

// Layouts from dyld's private mach-o/dyld_process_info.h.
typedef struct {
    uint64_t timestamp;
    uint32_t count;
    uint32_t initial_count;
    uint8_t phase;
} process_state;

enum {
    RUNNING_INITIALIZERS = 0x40,
    PROGRAM_RUNNING = 0x50,
    EVENT_IMAGES = 0,
    EVENT_MAIN = 1,
    EVENT_BEFORE_INITIALIZERS = 2,
};

// What `dyld_info` of a slot is while the list changes.
enum : uintptr_t { LIST_CHANGES = 1 };

typedef struct {
    uuid_t uuid;
    uint64_t address;
    bool no_cache;
    bool private_cache;
} cache_info;

typedef struct {
    uint64_t base;
    uuid_t uuid;
    dev_t dev;
    ino_t ino;
    char path[DARWIN_PATH_MAX];
} image_info;

typedef struct {
    process_state state;
    _Atomic unsigned references;
    image_info images[];
} image_list;

static image_list *published;
static size_t capacity;

static size_t list_size(size_t count) {
    return sizeof(image_list) + count * sizeof(image_info);
}

static void record_image(image_info *record, const darwin_image *image) {
    record->base = image->base;
    record->dev = image->dev;
    record->ino = image->ino;
    strlcpy(record->path, image->path, sizeof(record->path));
    for (darwin_commands commands = darwin_image_commands(image->header); darwin_next_command(&commands);) {
        const struct uuid_command *command = (const void *)commands.command;
        if (command->cmd == LC_UUID && command->cmdsize >= sizeof(*command)) {
            uuid_copy(record->uuid, command->uuid);
            return;
        }
    }
    uuid_clear(record->uuid);
}

static kern_return_t task_slot(task_read_t task, darwin_slot **slot) {
    if (task == mach_task_self()) {
        *slot = darwin_self;
        return KERN_SUCCESS;
    }
    int pid;
    kern_return_t error = pid_for_task(task, &pid);
    if (error != KERN_SUCCESS) {
        return error;
    }
    *slot = darwin_member(darwin_runtime.registry, pid);
    return *slot ? KERN_SUCCESS : KERN_INVALID_TASK;
}

static kern_return_t read_directory(task_read_t task, const darwin_slot *slot, uint64_t timestamp,
                                    image_list **result) {
    uintptr_t address = slot->dyld_info;
    if (!address) {
        return KERN_NOT_SUPPORTED;
    }
    if (address == LIST_CHANGES) {
        return KERN_ABORTED;
    }
    process_state state;
    vm_size_t copied;
    kern_return_t error = vm_read_overwrite(task, address, sizeof(state), (vm_address_t)&state, &copied);
    if (error != KERN_SUCCESS) {
        return address == slot->dyld_info ? error : KERN_ABORTED;
    }
    if (copied != sizeof(state) || !state.timestamp || address != slot->dyld_info) {
        return KERN_ABORTED;
    }
    if (state.timestamp == timestamp) {
        return KERN_SUCCESS;
    }
    size_t size = list_size(state.count);
    image_list *copy = runtime_malloc(size);
    if (!copy) {
        return KERN_RESOURCE_SHORTAGE;
    }
    error = vm_read_overwrite(task, address, size, (vm_address_t)copy, &copied);
    uint64_t end;
    if (error == KERN_SUCCESS && copied == size) {
        error = vm_read_overwrite(task, address, sizeof(end), (vm_address_t)&end, &copied);
        if (error == KERN_SUCCESS && copied == sizeof(end) && end == state.timestamp && copy->state.timestamp == end &&
            copy->state.count == state.count && address == slot->dyld_info) {
            *result = copy;
            return KERN_SUCCESS;
        }
    }
    runtime_free(copy);
    return error == KERN_SUCCESS || address != slot->dyld_info ? KERN_ABORTED : error;
}

static image_list *shim__dyld_process_info_create(task_read_t task, uint64_t timestamp, kern_return_t *kr) {
    image_list *copy = nullptr;
    darwin_slot *slot;
    kern_return_t error = task_slot(task, &slot);
    if (error == KERN_SUCCESS) {
        if (slot == darwin_self) {
            darwin_loader_lock();
            if (timestamp != published->state.timestamp) {
                size_t size = list_size(published->state.count);
                copy = runtime_malloc(size);
                if (copy) {
                    memcpy(copy, published, size);
                } else {
                    error = KERN_RESOURCE_SHORTAGE;
                }
            }
            darwin_loader_unlock();
        } else {
            error = read_directory(task, slot, timestamp, &copy);
        }
    }
    if (copy) {
        copy->references = 1;
    }
    if (kr) {
        *kr = error;
    }
    return copy;
}
DARWIN_SHIM(_dyld_process_info_create)

static void shim__dyld_process_info_retain(image_list *info) {
    ++info->references;
}
DARWIN_SHIM(_dyld_process_info_retain)

static void shim__dyld_process_info_release(image_list *info) {
    if (!--info->references) {
        runtime_free(info);
    }
}
DARWIN_SHIM(_dyld_process_info_release)

static void shim__dyld_process_info_get_state(const image_list *info, process_state *state) {
    *state = info->state;
}
DARWIN_SHIM(_dyld_process_info_get_state)

static uint32_t shim__dyld_process_info_get_platform(const image_list *) {
    return PLATFORM_MACOS;
}
DARWIN_SHIM(_dyld_process_info_get_platform)

static void shim__dyld_process_info_get_cache(const image_list *, cache_info *cache) {
    *cache = (cache_info){.no_cache = true};
}
DARWIN_SHIM(_dyld_process_info_get_cache)

static void shim__dyld_process_info_get_aot_cache(const image_list *, void *cache) {
    memset(cache, 0, sizeof(uuid_t) + sizeof(uint64_t));
}
DARWIN_SHIM(_dyld_process_info_get_aot_cache)

static void shim__dyld_process_info_for_each_aot_image(const image_list *,
                                                       bool (^)(uint64_t, uint64_t, uint64_t, uint8_t *, size_t)) {}
DARWIN_SHIM(_dyld_process_info_for_each_aot_image)

static void shim__dyld_process_info_for_each_image(const image_list *info,
                                                   void (^callback)(uint64_t, const uuid_t, const char *)) {
    for (uint32_t i = 0; i < info->state.count; ++i) {
        const image_info *image = &info->images[i];
        callback(image->base, image->uuid, image->path);
    }
}
DARWIN_SHIM(_dyld_process_info_for_each_image)

// dyld_image_t also comes from the host shared-cache APIs and dyld_process_snapshot_t from
// dyld_process_snapshot_create_from_data. Both are opaque, pointer-aligned libdyld objects.
static void *guest_handle(const void *p) {
    return (void *)((uintptr_t)p | 1);
}

static bool is_guest(const void *p) {
    return (uintptr_t)p & 1;
}

static void *guest_object(const void *p) {
    return (void *)((uintptr_t)p & ~(uintptr_t)1);
}

#define HOST(name) ((typeof(&shim_##name))dlsym(darwin_libsystem_handle, #name))

typedef struct {
    task_read_t task;
} process;

static process *shim_dyld_process_create_for_task(task_read_t task, kern_return_t *kr) {
    darwin_slot *slot;
    kern_return_t error = task_slot(task, &slot);
    process *result = nullptr;
    if (error == KERN_SUCCESS) {
        result = runtime_malloc(sizeof(*result));
        if (!result) {
            error = KERN_RESOURCE_SHORTAGE;
        } else {
            error = mach_port_mod_refs(mach_task_self(), task, MACH_PORT_RIGHT_SEND, 1);
            if (error == KERN_SUCCESS) {
                result->task = task;
            } else {
                runtime_free(result);
                result = nullptr;
            }
        }
    }
    if (kr) {
        *kr = error;
    }
    return result;
}
DARWIN_SHIM(dyld_process_create_for_task)

static process *shim_dyld_process_create_for_current_task(void) {
    return shim_dyld_process_create_for_task(mach_task_self(), nullptr);
}
DARWIN_SHIM(dyld_process_create_for_current_task)

static void *shim_dyld_process_snapshot_create_for_process(process *p, kern_return_t *kr) {
    image_list *snapshot = shim__dyld_process_info_create(p->task, 0, kr);
    return snapshot ? guest_handle(snapshot) : nullptr;
}
DARWIN_SHIM(dyld_process_snapshot_create_for_process)

static void shim_dyld_process_snapshot_dispose(void *snapshot) {
    if (is_guest(snapshot)) {
        shim__dyld_process_info_release(guest_object(snapshot));
    } else {
        HOST(dyld_process_snapshot_dispose)(snapshot);
    }
}
DARWIN_SHIM(dyld_process_snapshot_dispose)

static void *shim_dyld_process_snapshot_get_shared_cache(void *snapshot) {
    return is_guest(snapshot) ? nullptr : HOST(dyld_process_snapshot_get_shared_cache)(snapshot);
}
DARWIN_SHIM(dyld_process_snapshot_get_shared_cache)

static void *shim_dyld_process_snapshot_create_metrics(void *snapshot) {
    if (is_guest(snapshot)) {
        return nullptr;
    }
    typeof(&shim_dyld_process_snapshot_create_metrics) create = HOST(dyld_process_snapshot_create_metrics);
    return create ? create(snapshot) : nullptr;
}
DARWIN_SHIM(dyld_process_snapshot_create_metrics)

// MARK: - Image introspection

typedef struct {
    _Atomic unsigned references;
    image_info record;
    dispatch_once_t once;
    darwin_image backing;
} image_view;

static image_view *image_create(const image_info *record) {
    image_view *image = runtime_calloc(1, sizeof(*image));
    image->references = 1;
    image->record = *record;
    return image;
}

static void image_release(image_view *image) {
    if (!--image->references) {
        if (image->backing.file) {
            darwin_fd_unmap(image->backing.file, image->backing.file_size);
        }
        runtime_free(image);
    }
}

static const darwin_image *backing_file(image_view *image) {
    dispatch_once(&image->once, ^{
        const image_info *record = &image->record;
        int fd = darwin_namespace_open(&darwin_runtime, record->path, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            if (darwin_image_read(&image->backing, fd) != 0 || image->backing.dev != record->dev ||
                image->backing.ino != record->ino) {
                image->backing.header = nullptr;
            }
            shim_close(fd);
        }
    });
    return image->backing.header ? &image->backing : nullptr;
}

static void shim_dyld_process_snapshot_for_each_image(void *snapshot, void (^callback)(void *)) {
    if (!is_guest(snapshot)) {
        HOST(dyld_process_snapshot_for_each_image)(snapshot, callback);
        return;
    }
    const image_list *list = guest_object(snapshot);
    for (uint32_t i = 0; i < list->state.count; ++i) {
        image_view *image = image_create(&list->images[i]);
        callback(guest_handle(image));
        image_release(image);
    }
}
DARWIN_SHIM(dyld_process_snapshot_for_each_image)

static const char *shim_dyld_image_get_file_path(void *handle) {
    if (!is_guest(handle)) {
        typeof(&shim_dyld_image_get_file_path) path = HOST(dyld_image_get_file_path);
        return path ? path(handle) : nullptr;
    }
    image_view *image = guest_object(handle);
    return image->record.path;
}
DARWIN_SHIM(dyld_image_get_file_path)

static bool shim_dyld_image_copy_uuid(void *handle, uuid_t *uuid) {
    if (!is_guest(handle)) {
        return HOST(dyld_image_copy_uuid)(handle, uuid);
    }
    image_view *image = guest_object(handle);
    if (uuid_is_null(image->record.uuid)) {
        return false;
    }
    uuid_copy(*uuid, image->record.uuid);
    return true;
}
DARWIN_SHIM(dyld_image_copy_uuid)

static const char *shim_dyld_image_get_installname(void *handle) {
    if (!is_guest(handle)) {
        return HOST(dyld_image_get_installname)(handle);
    }
    const darwin_image *file = backing_file(guest_object(handle));
    return file != nullptr ? darwin_install_name(file->header) : nullptr;
}
DARWIN_SHIM(dyld_image_get_installname)

typedef void (^segment_reader)(const char *, uint64_t, uint64_t, int);
typedef void (^section_reader)(const char *, const char *, uint64_t, uint64_t);
typedef void (^content_reader)(const void *, uint64_t, uint64_t);

static bool visit_segments(image_view *image, bool include_pagezero,
                           bool (^visit)(const struct segment_command_64 *, const char *, uint64_t)) {
    const darwin_image *file = backing_file(image);
    if (!file) {
        return false;
    }
    uint64_t slide = image->record.base - file->vm_base;
    for (darwin_commands commands = darwin_image_commands(file->header); darwin_next_command(&commands);) {
        const struct segment_command_64 *segment = (const void *)commands.command;
        if (segment->cmd != LC_SEGMENT_64) {
            continue;
        }
        char name[17] = {};
        memcpy(name, segment->segname, 16);
        if ((include_pagezero || strcmp(name, "__PAGEZERO")) && !visit(segment, name, slide)) {
            break;
        }
    }
    return true;
}

static void shim__dyld_process_info_for_each_segment(const image_list *list, uint64_t base,
                                                     void (^callback)(uint64_t, uint64_t, const char *)) {
    for (uint32_t i = 0; i < list->state.count; ++i) {
        if (list->images[i].base == base) {
            image_view *image = image_create(&list->images[i]);
            visit_segments(image, true, ^bool(const struct segment_command_64 *s, const char *name, uint64_t slide) {
                callback(s->vmaddr + slide, s->vmsize, name);
                return true;
            });
            image_release(image);
            break;
        }
    }
}
DARWIN_SHIM(_dyld_process_info_for_each_segment)

static bool shim_dyld_image_for_each_segment_info(void *handle, segment_reader callback) {
    if (!is_guest(handle)) {
        return HOST(dyld_image_for_each_segment_info)(handle, callback);
    }
    return visit_segments(guest_object(handle), false,
                          ^bool(const struct segment_command_64 *s, const char *name, uint64_t slide) {
                              callback(name, s->vmaddr + slide, s->vmsize, s->initprot);
                              return true;
                          });
}
DARWIN_SHIM(dyld_image_for_each_segment_info)

static bool shim_dyld_image_for_each_section_info(void *handle, section_reader callback) {
    if (!is_guest(handle)) {
        return HOST(dyld_image_for_each_section_info)(handle, callback);
    }
    return visit_segments(guest_object(handle), false,
                          ^bool(const struct segment_command_64 *s, const char *name, uint64_t slide) {
                              const struct section_64 *sections = (const void *)(s + 1);
                              for (uint32_t i = 0; i < s->nsects; ++i) {
                                  char section[17] = {};
                                  memcpy(section, sections[i].sectname, 16);
                                  callback(name, section, sections[i].addr + slide, sections[i].size);
                              }
                              return true;
                          });
}
DARWIN_SHIM(dyld_image_for_each_section_info)

// ProcessAtlas::Image exposes the on-disk contents, addressed as if slid in the inspected task.
static bool image_content(image_view *image, const char *segment, const char *section, content_reader callback) {
    __block bool found = false;
    visit_segments(image, false, ^bool(const struct segment_command_64 *s, const char *name, uint64_t slide) {
        if (strcmp(name, segment)) {
            return true;
        }
        uint64_t offset = 0, size = s->vmsize;
        if (section) {
            const struct section_64 *sections = (const void *)(s + 1);
            uint32_t i = 0;
            while (i < s->nsects && strncmp(section, sections[i].sectname, 16)) {
                ++i;
            }
            if (i == s->nsects) {
                return false;
            }
            offset = sections[i].addr - s->vmaddr;
            size = sections[i].size;
            if (offset > s->vmsize || size > s->vmsize - offset) {
                return false;
            }
        }
        uint64_t bytes = offset < s->filesize ? MIN(size, s->filesize - offset) : 0;
        const void *start = bytes ? image->backing.slice + s->fileoff + offset : nullptr;
        void *buffer = nullptr;
        if (bytes < size) {
            buffer = runtime_calloc(1, size);
            if (!buffer) {
                return false;
            }
            if (bytes) {
                memcpy(buffer, start, bytes);
            }
            start = buffer;
        }
        callback(start, s->vmaddr + slide + offset, size);
        runtime_free(buffer);
        found = true;
        return false;
    });
    return found;
}

static bool shim_dyld_image_content_for_segment(void *handle, const char *name, content_reader callback) {
    if (!is_guest(handle)) {
        return HOST(dyld_image_content_for_segment)(handle, name, callback);
    }
    return image_content(guest_object(handle), name, nullptr, callback);
}
DARWIN_SHIM(dyld_image_content_for_segment)

static bool shim_dyld_image_content_for_section(void *handle, const char *segment, const char *section,
                                                content_reader callback) {
    if (!is_guest(handle)) {
        return HOST(dyld_image_content_for_section)(handle, segment, section, callback);
    }
    return image_content(guest_object(handle), segment, section, callback);
}
DARWIN_SHIM(dyld_image_content_for_section)

static bool shim_dyld_image_local_nlist_content_4Symbolication(void *handle,
                                                               void (^callback)(const void *, uint64_t, const char *)) {
    return !is_guest(handle) && HOST(dyld_image_local_nlist_content_4Symbolication)(handle, callback);
}
DARWIN_SHIM(dyld_image_local_nlist_content_4Symbolication)

static void shim_dyld_image_retain_4HWTrace(void *handle) {
    if (is_guest(handle)) {
        image_view *image = guest_object(handle);
        ++image->references;
    } else {
        typeof(&shim_dyld_image_retain_4HWTrace) retain = HOST(dyld_image_retain_4HWTrace);
        if (retain) {
            retain(handle);
        }
    }
}
DARWIN_SHIM(dyld_image_retain_4HWTrace)

static void shim_dyld_image_release_4HWTrace(void *handle) {
    if (is_guest(handle)) {
        image_release(guest_object(handle));
    } else {
        typeof(&shim_dyld_image_release_4HWTrace) release = HOST(dyld_image_release_4HWTrace);
        if (release) {
            release(handle);
        }
    }
}
DARWIN_SHIM(dyld_image_release_4HWTrace)

static dispatch_data_t shim_dyld_image_segment_data_4HWTrace(void *handle, const char *segment) {
    if (!is_guest(handle)) {
        typeof(&shim_dyld_image_segment_data_4HWTrace) read = HOST(dyld_image_segment_data_4HWTrace);
        return read ? (read)(handle, segment) : nullptr;
    }
    __block dispatch_data_t data = nullptr;
    image_content(guest_object(handle), segment, nullptr, ^(const void *bytes, uint64_t, uint64_t length) {
        data = dispatch_data_create(bytes, length, nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    });
    return data;
}
DARWIN_SHIM(dyld_image_segment_data_4HWTrace)

// MARK: - Notifications

typedef void (^legacy_notification)(bool, uint64_t, uint64_t, const uuid_t, const char *);
typedef void (^image_notification)(void *, bool);

typedef struct subscription {
    struct subscription *next;
    process *owner;
    unsigned references;
    uint32_t handle;
    dispatch_queue_t queue;
    legacy_notification legacy;
    image_notification image;
    dispatch_block_t ended;
    uint32_t event;
    dispatch_block_t notify;
    // Of another process, which sends its events to the port.
    task_read_t task;
    mach_port_t port;
    dispatch_source_t source;
    // The images of events until then are known already.
    uint64_t seen;
} subscription;

static subscription *subscriptions;
static uint32_t next_handle;

enum {
    EVENT_MESSAGE = 0x53574459,
    // DYLD_MAX_PROCESS_INFO_NOTIFY_COUNT of XNU.
    OBSERVER_COUNT = 8,
};

typedef struct {
    mach_msg_header_t header;
    uint32_t event;
    uint32_t load;
    uint64_t timestamp;
    image_info image;
} event_message;

// Has every process that registered with the kernel for this one handle the event before this one continues, as dyld
// does.
static void broadcast(event_message *message, const image_info *images, size_t count) {
    mach_port_name_t observers[OBSERVER_COUNT] = {};
    natural_t observer_count = OBSERVER_COUNT;
    if (task_dyld_process_info_notify_get(observers, &observer_count) != KERN_SUCCESS || !observer_count) {
        return;
    }
    mach_port_t reply = MACH_PORT_NULL;
    mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &reply);
    for (size_t index = 0; reply && index < count; ++index) {
        if (images) {
            message->image = images[index];
        }
        for (natural_t i = 0; i < observer_count; ++i) {
            if (!MACH_PORT_VALID(observers[i])) {
                continue;
            }
            message->header = (mach_msg_header_t){
                .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE),
                .msgh_size = sizeof(*message),
                .msgh_remote_port = observers[i],
                .msgh_local_port = reply,
                .msgh_id = EVENT_MESSAGE,
            };
            if (mach_msg(&message->header, MACH_SEND_MSG, sizeof(*message), 0, MACH_PORT_NULL, 0, MACH_PORT_NULL) !=
                MACH_MSG_SUCCESS) {
                mach_port_deallocate(mach_task_self(), observers[i]);
                observers[i] = MACH_PORT_NULL;
                continue;
            }

            // The kernel answers once the observer drops the message, or ends.
            struct {
                mach_msg_header_t header;
                mach_msg_max_trailer_t trailer;
            } answer;

            mach_msg(&answer.header, MACH_RCV_MSG, 0, sizeof(answer), reply, 0, MACH_PORT_NULL);
        }
    }
    for (natural_t i = 0; i < observer_count; ++i) {
        if (MACH_PORT_VALID(observers[i])) {
            mach_port_deallocate(mach_task_self(), observers[i]);
        }
    }
    if (reply) {
        mach_port_mod_refs(mach_task_self(), reply, MACH_PORT_RIGHT_RECEIVE, -1);
    }
}

static void broadcast_images(const image_info *images, size_t count, bool load, uint64_t timestamp) {
    broadcast(&(event_message){.event = EVENT_IMAGES, .load = load, .timestamp = timestamp}, images, count);
}

static kern_return_t watch(subscription *sub, task_read_t task) {
    mach_port_t port, previous = MACH_PORT_NULL;
    kern_return_t error = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
    if (error != KERN_SUCCESS) {
        return error;
    }
    // The kernel drops its send right when the process ends.
    error = mach_port_request_notification(mach_task_self(), port, MACH_NOTIFY_NO_SENDERS, 1, port,
                                           MACH_MSG_TYPE_MAKE_SEND_ONCE, &previous);
    if (error == KERN_SUCCESS) {
        error = task_dyld_process_info_notify_register(task, port);
    }
    if (error != KERN_SUCCESS) {
        mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1);
        return error;
    }
    mach_port_mod_refs(mach_task_self(), task, MACH_PORT_RIGHT_SEND, 1);
    sub->task = task;
    sub->port = port;
    return KERN_SUCCESS;
}

static void subscription_free(subscription *sub) {
    if (sub->port) {
        task_dyld_process_info_notify_deregister(sub->task, sub->port);
        mach_port_mod_refs(mach_task_self(), sub->port, MACH_PORT_RIGHT_RECEIVE, -1);
        mach_port_deallocate(mach_task_self(), sub->task);
    }
    dispatch_release(sub->queue);
    Block_release(sub->legacy);
    Block_release(sub->image);
    Block_release(sub->ended);
    Block_release(sub->notify);
    runtime_free(sub);
}

// Handles the next event of another process. Returns false once that has ended.
static bool deliver(subscription *sub) {
    struct {
        event_message message;
        mach_msg_max_trailer_t trailer;
    } buffer;

    event_message *message = &buffer.message;
    mach_msg_header_t *header = &message->header;
    if (mach_msg(header, MACH_RCV_MSG, 0, sizeof(buffer), sub->port, 0, MACH_PORT_NULL) != MACH_MSG_SUCCESS) {
        return true;
    }
    bool ended = header->msgh_id == MACH_NOTIFY_NO_SENDERS;
    if (header->msgh_id == EVENT_MESSAGE && header->msgh_size == sizeof(*message) &&
        !(header->msgh_bits & MACH_MSGH_BITS_COMPLEX)) {
        if (message->event != EVENT_IMAGES) {
            darwin_loader_lock();
            dispatch_block_t notify = message->event == sub->event ? Block_copy(sub->notify) : nullptr;
            darwin_loader_unlock();
            if (notify) {
                notify();
                Block_release(notify);
            }
        } else if (message->timestamp > sub->seen) {
            message->image.path[sizeof(message->image.path) - 1] = '\0';
            if (sub->legacy) {
                sub->legacy(!message->load, message->timestamp, message->image.base, message->image.uuid,
                            message->image.path);
            } else if (sub->image) {
                image_view *image = image_create(&message->image);
                sub->image(guest_handle(image), message->load);
                image_release(image);
            }
        }
    }
    mach_msg_destroy(header);
    return !ended;
}

static void listen_events(subscription *sub) {
    dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_MACH_RECV, sub->port, 0, sub->queue);
    sub->source = source;
    dispatch_source_set_event_handler(source, ^{
        if (!deliver(sub) && sub->ended) {
            sub->ended();
        }
    });
    dispatch_source_set_cancel_handler(source, ^{
        subscription_free(sub);
        dispatch_release(source);
    });
    dispatch_activate(source);
}

static subscription *subscribe(process *owner, task_read_t task, dispatch_queue_t queue, kern_return_t *kr) {
    darwin_slot *slot;
    kern_return_t error = task_slot(task, &slot);
    subscription *sub = nullptr;
    if (error == KERN_SUCCESS) {
        sub = runtime_calloc(1, sizeof(*sub));
        error = !sub ? KERN_RESOURCE_SHORTAGE : slot == darwin_self ? KERN_SUCCESS : watch(sub, task);
        if (error == KERN_SUCCESS) {
            dispatch_retain(queue);
            sub->queue = queue;
            sub->owner = owner;
            sub->references = 1;
            sub->event = EVENT_MAIN;
            sub->handle = ++next_handle;
            sub->next = subscriptions;
            subscriptions = sub;
        } else {
            runtime_free(sub);
            sub = nullptr;
        }
    }
    if (kr) {
        *kr = error;
    }
    return sub;
}

// The caller cancels what this returns once it no longer holds the lock.
static subscription *unsubscribe(process *owner, uint32_t handle) {
    subscription **link = &subscriptions, *removed = nullptr;
    while (*link) {
        subscription *sub = *link;
        if (sub->owner == owner && (!handle || sub->handle == handle)) {
            *link = sub->next;
            sub->next = removed;
            removed = sub;
        } else {
            link = &sub->next;
        }
    }
    return removed;
}

static void cancel(subscription *removed) {
    while (removed) {
        subscription *sub = removed;
        removed = sub->next;
        if (sub->source) {
            dispatch_source_cancel(sub->source);
        } else {
            subscription_free(sub);
        }
    }
}

static void shim_dyld_process_dispose(process *p) {
    darwin_loader_lock();
    subscription *removed = unsubscribe(p, 0);
    darwin_loader_unlock();
    cancel(removed);
    mach_port_deallocate(mach_task_self(), p->task);
    runtime_free(p);
}
DARWIN_SHIM(dyld_process_dispose)

static subscription *shim__dyld_process_info_notify(task_read_t task, dispatch_queue_t queue,
                                                    legacy_notification notify, dispatch_block_t ended,
                                                    kern_return_t *kr) {
    notify = Block_copy(notify);
    ended = ended ? Block_copy(ended) : nullptr;
    darwin_loader_lock();
    subscription *sub = subscribe(nullptr, task, queue, kr);
    if (sub) {
        sub->legacy = notify;
        sub->ended = ended;
        if (sub->port) {
            listen_events(sub);
        }
    }
    darwin_loader_unlock();
    if (!sub) {
        Block_release(notify);
        Block_release(ended);
    }
    return sub;
}
DARWIN_SHIM(_dyld_process_info_notify)

static void shim__dyld_process_info_notify_main(subscription *sub, dispatch_block_t callback) {
    callback = Block_copy(callback);
    darwin_loader_lock();
    dispatch_block_t previous = sub->notify;
    sub->notify = callback;
    darwin_loader_unlock();
    Block_release(previous);
}
DARWIN_SHIM(_dyld_process_info_notify_main)

static void shim__dyld_process_info_notify_retain(subscription *sub) {
    darwin_loader_lock();
    ++sub->references;
    darwin_loader_unlock();
}
DARWIN_SHIM(_dyld_process_info_notify_retain)

static void shim__dyld_process_info_notify_release(subscription *sub) {
    darwin_loader_lock();
    subscription *removed = --sub->references ? nullptr : unsubscribe(nullptr, sub->handle);
    darwin_loader_unlock();
    cancel(removed);
}
DARWIN_SHIM(_dyld_process_info_notify_release)

// ProcessAtlas replays the initial snapshot synchronously during registration.
static kern_return_t replay(subscription *sub, image_notification notify) {
    image_list *snapshot = nullptr;
    kern_return_t error;
    if (sub->port) {
        darwin_slot *slot;
        error = task_slot(sub->task, &slot);
        if (error == KERN_SUCCESS) {
            // An event follows each change of the list, and tells of nothing that the next snapshot lacks.
            sub->seen = UINT64_MAX;
            while ((error = read_directory(sub->task, slot, 0, &snapshot)) == KERN_ABORTED && deliver(sub)) {}
            sub->seen = snapshot ? snapshot->state.timestamp : 0;
        }
        if (error == KERN_NOT_SUPPORTED) {
            // It did not load the program yet.
            return KERN_SUCCESS;
        }
        if (snapshot) {
            snapshot->references = 1;
        }
    } else {
        snapshot = shim__dyld_process_info_create(mach_task_self(), 0, &error);
    }
    if (snapshot) {
        shim_dyld_process_snapshot_for_each_image(guest_handle(snapshot), ^(void *image) { notify(image, true); });
        shim__dyld_process_info_release(snapshot);
    }
    return error;
}

static uint32_t shim_dyld_process_register_for_image_notifications(process *p, kern_return_t *kr,
                                                                   dispatch_queue_t queue, image_notification notify) {
    image_notification copy = Block_copy(notify);
    darwin_loader_lock();
    subscription *sub = subscribe(p, p->task, queue, kr), *removed = nullptr;
    uint32_t handle = 0;
    if (sub) {
        sub->image = copy;
        handle = sub->handle;
        bool other = sub->port != MACH_PORT_NULL;
        if (other) {
            darwin_loader_unlock();
        }
        kern_return_t error = replay(sub, notify);
        if (other) {
            darwin_loader_lock();
        }
        if (error != KERN_SUCCESS) {
            removed = unsubscribe(p, handle);
            handle = 0;
        } else if (other) {
            listen_events(sub);
        }
        if (kr) {
            *kr = error;
        }
    }
    darwin_loader_unlock();
    cancel(removed);
    if (!sub) {
        Block_release(copy);
    }
    return handle;
}
DARWIN_SHIM(dyld_process_register_for_image_notifications)

static uint32_t shim_dyld_process_register_for_event_notification(process *p, kern_return_t *kr, uint32_t event,
                                                                  dispatch_queue_t queue, dispatch_block_t notify) {
    notify = Block_copy(notify);
    darwin_loader_lock();
    subscription *sub = subscribe(p, p->task, queue, kr);
    uint32_t handle = 0;
    if (sub) {
        sub->event = event;
        sub->notify = notify;
        handle = sub->handle;
        if (sub->port) {
            listen_events(sub);
        }
    }
    darwin_loader_unlock();
    if (!sub) {
        Block_release(notify);
    }
    return handle;
}
DARWIN_SHIM(dyld_process_register_for_event_notification)

static void shim_dyld_process_unregister_for_notification(process *p, uint32_t handle) {
    darwin_loader_lock();
    subscription *removed = unsubscribe(p, handle);
    darwin_loader_unlock();
    cancel(removed);
}
DARWIN_SHIM(dyld_process_unregister_for_notification)

static void notify_image(const image_info *record, bool load, uint64_t timestamp) {
    for (subscription *sub = subscriptions; sub; sub = sub->next) {
        legacy_notification legacy = sub->legacy;
        image_notification notify = sub->image;
        if (!sub->port && (legacy || notify)) {
            image_view *image = image_create(record);
            dispatch_async(sub->queue, ^{
                if (legacy) {
                    legacy(!load, timestamp, image->record.base, image->record.uuid, image->record.path);
                } else {
                    notify(guest_handle(image), load);
                }
                image_release(image);
            });
        }
    }
}

void darwin_dyld_added(darwin_image *const *images, size_t count, bool initial) {
    if (!count) {
        return;
    }
    darwin_self->dyld_info = LIST_CHANGES;
    size_t start = published ? published->state.count : 0;
    if (start + count > capacity) {
        capacity = MAX(capacity * 2, start + count);
        published = runtime_realloc(published, list_size(capacity));
    }
    if (initial) {
        published->references = 0;
        published->state = (process_state){.initial_count = (uint32_t)count, .phase = RUNNING_INITIALIZERS};
    }
    uint64_t timestamp = mach_absolute_time();
    for (size_t i = 0; i < count; ++i) {
        image_info *record = &published->images[start + i];
        *record = (image_info){};
        record_image(record, images[i]);
        notify_image(record, true, timestamp);
    }
    published->state.count = (uint32_t)(start + count);
    published->state.timestamp = timestamp;
    darwin_self->dyld_info = (uintptr_t)published;
    broadcast_images(&published->images[start], count, true, timestamp);
}

void darwin_dyld_removed(darwin_image *const *images, size_t count) {
    if (!count) {
        return;
    }
    darwin_self->dyld_info = LIST_CHANGES;
    uint64_t timestamp = mach_absolute_time();
    image_info *gone = runtime_malloc(count * sizeof(*gone));
    size_t removed = 0;
    for (size_t i = 0; i < published->state.count; ++i) {
        image_info *record = &published->images[i];
        if (removed < count && record->base == images[removed]->base) {
            notify_image(record, false, timestamp);
            if (gone) {
                gone[removed] = *record;
            }
            ++removed;
        } else if (removed) {
            published->images[i - removed] = *record;
        }
    }
    published->state.count -= (uint32_t)removed;
    published->state.timestamp = timestamp;
    darwin_self->dyld_info = (uintptr_t)published;
    if (gone) {
        broadcast_images(gone, removed, false, timestamp);
        runtime_free(gone);
    }
}

static void notify_event(uint32_t event) {
    for (subscription *sub = subscriptions; sub; sub = sub->next) {
        if (!sub->port && sub->notify && sub->event == event) {
            dispatch_async(sub->queue, sub->notify);
        }
    }
    broadcast(&(event_message){.event = event, .timestamp = published->state.timestamp}, nullptr, 1);
}

void darwin_dyld_initializing(void) {
    darwin_loader_lock();
    notify_event(EVENT_BEFORE_INITIALIZERS);
    darwin_loader_unlock();
}

void darwin_dyld_main(void) {
    darwin_loader_lock();
    published->state.phase = PROGRAM_RUNNING;
    notify_event(EVENT_MAIN);
    darwin_loader_unlock();
}
