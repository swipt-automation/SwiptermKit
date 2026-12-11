#include "darwin_internal.h"

#include <Block.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dirent.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <libkern/OSByteOrder.h>
#include <mach-o/loader.h>
#include <mach/message.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xpc/xpc.h>

// Private exports of libxpc that guests import.
void xpc_connection_get_audit_token(xpc_connection_t connection, audit_token_t *token);
xpc_object_t xpc_connection_copy_entitlement_value(xpc_connection_t connection, const char *entitlement);
void xpc_dictionary_get_audit_token(xpc_object_t dictionary, audit_token_t *token);
bool xpc_dictionary_expects_reply(xpc_object_t dictionary);
void xpc_add_bundle(const char *path, int flags);

typedef void (^event_handler)(xpc_object_t event);
typedef void (*connection_handler)(xpc_connection_t connection);

// The connection errors, which are constant objects.
#define ERROR_INVALID ((xpc_object_t)XPC_ERROR_CONNECTION_INVALID)
#define ERROR_INTERRUPTED ((xpc_object_t)XPC_ERROR_CONNECTION_INTERRUPTED)

enum : uint64_t {
    MACH_SERVICE_LISTENER = 1 << 0,
    MACH_SERVICE_PRIVILEGED = 1 << 1,
};

// Guards every record below. Guest code and calls that block never run with it held.
static pthread_mutex_t xpc_lock = PTHREAD_MUTEX_INITIALIZER;
// Signals replies that arrived and jobs that finished starting.
static pthread_cond_t xpc_cond = PTHREAD_COND_INITIALIZER;
// Host objects of connections and the cleanup of records run here.
static dispatch_queue_t host_queue;
static pthread_once_t xpc_once = PTHREAD_ONCE_INIT;

[[noreturn]] static void client_bug(const char *message) {
    char text[256];
    snprintf(text, sizeof(text), "BUG IN CLIENT OF LIBXPC: %s", message);
    darwin_process_terminate(SIGTRAP, text);
}

static void release_later(xpc_object_t object) {
    dispatch_async_f(host_queue, object, (dispatch_function_t)xpc_release);
}

// MARK: - Attachments

// Guests hold the host's XPC objects; what the runtime keeps about one of them hangs off the object and goes away with
// it, on whatever thread releases it last.
typedef enum : uint8_t {
    ATTACH_CONNECTION,
    ATTACH_ENDPOINT,
    ATTACH_FD,
    ATTACH_MESSAGE,
    ATTACH_COUNT,
} attach_kind;

typedef struct {
    void *data;
    void (*release)(void *data);
} attachment;

static char attach_keys[ATTACH_COUNT];
static Class attachment_class;

static void attachment_dealloc(id self, SEL selector) {
    attachment *ivars = object_getIndexedIvars(self);
    ivars->release(ivars->data);
    struct objc_super super = {self, class_getSuperclass(attachment_class)};
    ((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&super, selector);
}

static void xpc_global_init(void) {
    host_queue = dispatch_queue_create("com.apple.xpc.runtime", DISPATCH_QUEUE_SERIAL);
    attachment_class = objc_allocateClassPair(objc_getClass("NSObject"), "SwiptermDarwinXPCAttachment", 0);
    class_addMethod(attachment_class, sel_registerName("dealloc"), (IMP)attachment_dealloc, "v@:");
    objc_registerClassPair(attachment_class);
}

static void attach(xpc_object_t object, attach_kind kind, void *data, void (*release)(void *data)) {
    pthread_once(&xpc_once, xpc_global_init);
    id holder = class_createInstance(attachment_class, sizeof(attachment));
    *(attachment *)object_getIndexedIvars(holder) = (attachment){data, release};
    objc_setAssociatedObject((id)object, &attach_keys[kind], holder, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    ((void (*)(id, SEL))objc_msgSend)(holder, sel_registerName("release"));
}

static void *attached(xpc_object_t object, attach_kind kind) {
    id holder = objc_getAssociatedObject((id)object, &attach_keys[kind]);
    return holder == nil ? nullptr : ((attachment *)object_getIndexedIvars(holder))->data;
}

// MARK: - Identity

// The process at the other end of a connection, as of when the two connected.
typedef struct {
    pid_t pid;
    uint64_t serial;
    uid_t euid;
    uid_t ruid;
    uid_t auid;
    gid_t egid;
    gid_t rgid;
    au_asid_t asid;
    // The entitlements in the code signature of its executable, or nullptr.
    xpc_object_t entitlements;
} identity;

static xpc_object_t xpc_from_cf(CFTypeRef value);

static char *cf_string(CFTypeRef value) {
    if (value == nullptr || CFGetTypeID(value) != CFStringGetTypeID()) {
        return nullptr;
    }
    CFIndex size = CFStringGetMaximumSizeForEncoding(CFStringGetLength(value), kCFStringEncodingUTF8) + 1;
    char *string = malloc((size_t)size);
    if (!CFStringGetCString(value, string, size, kCFStringEncodingUTF8)) {
        free(string);
        return nullptr;
    }
    return string;
}

static void dictionary_add(const void *key, const void *value, void *context) {
    char *name = cf_string(key);
    xpc_object_t converted = name == nullptr ? nullptr : xpc_from_cf(value);
    if (converted != nullptr) {
        xpc_dictionary_set_value(context, name, converted);
        xpc_release(converted);
    }
    free(name);
}

static xpc_object_t xpc_from_cf(CFTypeRef value) {
    CFTypeID type = CFGetTypeID(value);
    if (type == CFDictionaryGetTypeID()) {
        xpc_object_t dictionary = xpc_dictionary_create(nullptr, nullptr, 0);
        CFDictionaryApplyFunction(value, dictionary_add, dictionary);
        return dictionary;
    }
    if (type == CFArrayGetTypeID()) {
        xpc_object_t array = xpc_array_create(nullptr, 0);
        for (CFIndex index = 0; index < CFArrayGetCount(value); ++index) {
            xpc_object_t element = xpc_from_cf(CFArrayGetValueAtIndex(value, index));
            if (element != nullptr) {
                xpc_array_append_value(array, element);
                xpc_release(element);
            }
        }
        return array;
    }
    if (type == CFStringGetTypeID()) {
        char *string = cf_string(value);
        xpc_object_t result = string == nullptr ? nullptr : xpc_string_create(string);
        free(string);
        return result;
    }
    if (type == CFBooleanGetTypeID()) {
        return xpc_bool_create(CFBooleanGetValue(value));
    }
    if (type == CFNumberGetTypeID()) {
        if (CFNumberIsFloatType(value)) {
            double number = 0;
            CFNumberGetValue(value, kCFNumberDoubleType, &number);
            return xpc_double_create(number);
        }
        int64_t number = 0;
        CFNumberGetValue(value, kCFNumberSInt64Type, &number);
        return xpc_int64_create(number);
    }
    if (type == CFDataGetTypeID()) {
        return xpc_data_create(CFDataGetBytePtr(value), (size_t)CFDataGetLength(value));
    }
    if (type == CFDateGetTypeID()) {
        return xpc_date_create((int64_t)((CFDateGetAbsoluteTime(value) + kCFAbsoluteTimeIntervalSince1970) * 1e9));
    }
    return nullptr;
}

// Code signature blobs (<Kernel/kern/cs_blobs.h>), big-endian.
enum : uint32_t {
    CSMAGIC_EMBEDDED_SIGNATURE = 0xfade0cc0,
    CSMAGIC_EMBEDDED_ENTITLEMENTS = 0xfade7171,
    CSSLOT_ENTITLEMENTS = 5,
};

// The entitlements property list embedded in the code signature of `image`, as a dictionary, or nullptr.
static xpc_object_t image_entitlements(const darwin_image *image) {
    const uint8_t *slice = image->slice;
    const struct mach_header_64 *header = (const struct mach_header_64 *)slice;
    const uint8_t *command = slice + sizeof(*header);
    const struct linkedit_data_command *signature = nullptr;
    for (uint32_t index = 0; index < header->ncmds && signature == nullptr; ++index) {
        const struct load_command *load = (const struct load_command *)command;
        if (load->cmd == LC_CODE_SIGNATURE) {
            signature = (const struct linkedit_data_command *)command;
        }
        command += load->cmdsize;
    }
    if (signature == nullptr || (size_t)signature->dataoff + signature->datasize > image->slice_size ||
        signature->datasize < 12) {
        return nullptr;
    }
    const uint8_t *blob = slice + signature->dataoff;
    uint32_t size = signature->datasize;
    if (OSReadBigInt32(blob, 0) != CSMAGIC_EMBEDDED_SIGNATURE) {
        return nullptr;
    }
    uint32_t count = OSReadBigInt32(blob, 8);
    for (uint32_t index = 0; index < count && 12 + (size_t)(index + 1) * 8 <= size; ++index) {
        uint32_t offset = OSReadBigInt32(blob, 16 + index * 8);
        if (OSReadBigInt32(blob, 12 + index * 8) != CSSLOT_ENTITLEMENTS || (size_t)offset + 8 > size) {
            continue;
        }
        uint32_t length = OSReadBigInt32(blob, offset + 4);
        if (OSReadBigInt32(blob, offset) != CSMAGIC_EMBEDDED_ENTITLEMENTS || length < 8 ||
            (size_t)offset + length > size) {
            return nullptr;
        }
        CFDataRef data = CFDataCreateWithBytesNoCopy(nullptr, blob + offset + 8, length - 8, kCFAllocatorNull);
        CFPropertyListRef list = CFPropertyListCreateWithData(nullptr, data, kCFPropertyListImmutable, nullptr, nullptr);
        CFRelease(data);
        xpc_object_t entitlements =
            list != nullptr && CFGetTypeID(list) == CFDictionaryGetTypeID() ? xpc_from_cf(list) : nullptr;
        if (list != nullptr) {
            CFRelease(list);
        }
        return entitlements;
    }
    return nullptr;
}

// The identity of the process `pid` of `container` while it runs a program.
static bool identity_of(darwin_container *container, pid_t pid, identity *out) {
    pthread_mutex_lock(&container->lock);
    darwin_process *process = darwin_process_find_locked(container, pid);
    bool found = process != nullptr && process->domain != nullptr;
    if (found) {
        const darwin_cred *cred = darwin_process_cred(process);
        const darwin_image *image = process->domain->main_image;
        *out = (identity){
            .pid = process->pid,
            .serial = process->serial,
            .euid = cred->uid,
            .ruid = cred->ruid,
            .auid = cred->auid,
            .egid = cred->groups[0],
            .rgid = cred->rgid,
            .asid = process->sid,
            .entitlements = image == nullptr ? nullptr : image_entitlements(image),
        };
    }
    pthread_mutex_unlock(&container->lock);
    return found;
}

// MARK: - Records

typedef struct job job;
typedef struct conn conn;
typedef struct reply reply;

typedef enum : uint8_t {
    // Created with a name or from an endpoint: connects to a listener on its first message.
    ROLE_CLIENT,
    // Anonymous, or the listener of a service: receives connections.
    ROLE_LISTENER,
    // A connection a listener received.
    ROLE_PEER,
} conn_role;

typedef enum : uint8_t {
    TARGET_NONE,
    TARGET_SERVICE,
    TARGET_LISTENER,
} target_kind;

// What a client connects to.
typedef struct target {
    target_kind kind;
    // TARGET_SERVICE: `name` in the namespace of the program `requester` running as `uid`. `xpc_service` limits the
    // lookup to its XPC services, `privileged` to the system domain.
    char *name;
    bool xpc_service;
    bool privileged;
    darwin_process_ref requester;
    uid_t uid;
    // TARGET_LISTENER, holding a reference.
    conn *listener;
} target;

struct conn {
    uint32_t refs;
    conn_role role;
    // The object guests hold: an activated anonymous listener of the host's libxpc that never receives anything,
    // whose attachment holds a reference to the record. nullptr once it is gone.
    xpc_connection_t object;
    // The program that uses the connection. A peer belongs to the instance of its job until its listener takes it.
    darwin_process_ref owner;
    // Events run on `queue`, which targets the queue the owner chose; messages leave from `send_queue`. Both start
    // inactive and are suspended together.
    dispatch_queue_t queue;
    dispatch_queue_t send_queue;
    bool activated;
    uint32_t suspends;
    bool cancelled;
    // Nothing leaves or arrives any more: the final error is on its way.
    bool ended;
    // No more events run: the object or its program is gone.
    bool closed;
    // The final error ran.
    bool finished;
    void *handler;
    // The handler of xpc_main, which receives only connections.
    connection_handler function;
    void *context;
    xpc_finalizer_t finalizer;
    char *name;
    char *invalidation;
    // ROLE_CLIENT.
    target target;
    // The job of the service of a client or of the name a listener checked in for, holding a reference. A peer that
    // waits for its job instance to check in for `service` is `pending`.
    job *job;
    char *service;
    bool pending;
    // The other end while connected, holding a reference.
    conn *peer;
    bool has_remote;
    identity remote;
    // A peer the runtime made holds its object until it finishes, or until it is cancelled without activation.
    xpc_connection_t runtime_ref;
    // Requests sent over the connection that wait for replies.
    reply *replies;
    conn *next;
};

static conn *connections;

struct reply {
    uint32_t refs;
    // The connection the request went over, while it waits.
    conn *conn;
    darwin_process_ref owner;
    // An asynchronous reply runs `handler` on `queue`, and keeps the connection object alive until then. A
    // synchronous reply wakes its waiter.
    dispatch_queue_t queue;
    void *handler;
    xpc_connection_t keep;
    bool done;
    // A synchronous reply: done, for its waiting thread, which it wakes.
    _Atomic bool finished;
    darwin_thread *waiter;
    xpc_object_t result;
    reply *next;
};

// What the runtime knows about a message it delivered or a reply the receiver created.
typedef struct {
    // The connection it arrived over or answers.
    xpc_connection_t connection;
    // A received request whose reply was not created yet.
    reply *request;
    // A reply dictionary: the request it answers.
    reply *answers;
} message_info;

// MARK: - Jobs

// A launchd job or an XPC service bundle: names in a namespace, served by one process at a time.
struct job {
    uint32_t refs;
    darwin_container *container;
    // The domain and the label, unique among the jobs of the container.
    char *key;
    char *label;
    char **names;
    size_t name_count;
    // An XPC service bundle, whose instance serves its name through xpc_main.
    bool bundle;
    // The program whose own XPC service this is; its instance ends with the program.
    darwin_process_ref domain_owner;
    char *path;
    char **argv;
    char **environment;
    char *directory;
    char *stdio[3];
    // The user the job runs as: `user` when it names one, else `uid`.
    char *user;
    uid_t uid;
    // The running instance, 0 for none, which holds a reference.
    pid_t pid;
    bool starting;
    job *next;
};

static job *jobs;

// Bundles that programs added to the namespace of their XPC services with xpc_add_bundle.
typedef struct registry {
    darwin_process_ref process;
    char *bundle;
    struct registry *next;
} registry;

static registry *registries;

static void strings_free(char **strings) {
    for (size_t index = 0; strings != nullptr && strings[index] != nullptr; ++index) {
        free(strings[index]);
    }
    free(strings);
}

static void job_free(job *job) {
    free(job->key);
    free(job->label);
    strings_free(job->names);
    free(job->path);
    strings_free(job->argv);
    strings_free(job->environment);
    free(job->directory);
    for (int index = 0; index < 3; ++index) {
        free(job->stdio[index]);
    }
    free(job->user);
    free(job);
}

static void job_release_locked(job *job) {
    if (--job->refs != 0) {
        return;
    }
    for (struct job **link = &jobs; *link != nullptr; link = &(*link)->next) {
        if (*link == job) {
            *link = job->next;
            break;
        }
    }
    job_free(job);
}

static bool job_serves(const job *job, const char *name) {
    for (size_t index = 0; index < job->name_count; ++index) {
        if (strcmp(job->names[index], name) == 0) {
            return true;
        }
    }
    return false;
}

// Makes `definition` the job of its key, unless that job runs, which keeps its definition. Returns a reference.
static job *job_install(job *definition) {
    pthread_mutex_lock(&xpc_lock);
    job *found = nullptr;
    for (job *candidate = jobs; candidate != nullptr && found == nullptr; candidate = candidate->next) {
        if (candidate->container == definition->container && strcmp(candidate->key, definition->key) == 0) {
            found = candidate;
        }
    }
    if (found == nullptr) {
        definition->refs = 1;
        definition->next = jobs;
        jobs = definition;
        pthread_mutex_unlock(&xpc_lock);
        return definition;
    }
    found->refs++;
    if (found->pid == 0 && !found->starting) {
        job swap = *found;
        *found = *definition;
        found->refs = swap.refs;
        found->next = swap.next;
        *definition = swap;
    }
    pthread_mutex_unlock(&xpc_lock);
    job_free(definition);
    return found;
}

static CFTypeRef dictionary_value(CFTypeRef dictionary, const char *key, CFTypeID type) {
    if (dictionary == nullptr) {
        return nullptr;
    }
    CFStringRef name = CFStringCreateWithCString(nullptr, key, kCFStringEncodingUTF8);
    CFTypeRef value = CFDictionaryGetValue(dictionary, name);
    CFRelease(name);
    return value != nullptr && CFGetTypeID(value) == type ? value : nullptr;
}

static char *dictionary_string(CFTypeRef dictionary, const char *key) {
    return cf_string(dictionary_value(dictionary, key, CFStringGetTypeID()));
}

static char **strings_append(char **strings, char *string) {
    size_t count = 0;
    while (strings != nullptr && strings[count] != nullptr) {
        count++;
    }
    strings = realloc(strings, (count + 2) * sizeof(char *));
    strings[count] = string;
    strings[count + 1] = nullptr;
    return strings;
}

static void environment_add(const void *key, const void *value, void *context) {
    char ***environment = context;
    char *name = cf_string(key);
    char *string = cf_string(value);
    if (name != nullptr && string != nullptr) {
        char *variable;
        asprintf(&variable, "%s=%s", name, string);
        *environment = strings_append(*environment, variable);
    }
    free(name);
    free(string);
}

// The EnvironmentVariables of `dictionary`.
static char **environment_of(CFTypeRef dictionary) {
    char **environment = calloc(1, sizeof(char *));
    CFTypeRef variables = dictionary_value(dictionary, "EnvironmentVariables", CFDictionaryGetTypeID());
    if (variables != nullptr) {
        CFDictionaryApplyFunction(variables, environment_add, &environment);
    }
    return environment;
}

// The property list dictionary at the guest path `path`.
static CFDictionaryRef plist_load(darwin_container *container, const char *path) {
    int fd = darwin_namespace_open(container, path, O_RDONLY);
    if (fd < 0) {
        return nullptr;
    }
    struct stat info;
    CFPropertyListRef list = nullptr;
    if (fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0 && info.st_size < 16 << 20) {
        uint8_t *bytes = malloc((size_t)info.st_size);
        if (pread(fd, bytes, (size_t)info.st_size, 0) == info.st_size) {
            CFDataRef data = CFDataCreateWithBytesNoCopy(nullptr, bytes, info.st_size, kCFAllocatorNull);
            list = CFPropertyListCreateWithData(nullptr, data, kCFPropertyListImmutable, nullptr, nullptr);
            CFRelease(data);
        }
        free(bytes);
    }
    close(fd);
    if (list != nullptr && CFGetTypeID(list) != CFDictionaryGetTypeID()) {
        CFRelease(list);
        list = nullptr;
    }
    return list;
}

typedef enum : uint8_t {
    DOMAIN_SYSTEM,
    DOMAIN_USER,
    DOMAIN_PROCESS,
} job_domain;

typedef struct {
    darwin_container *container;
    const char *name;
    job_domain domain;
    uid_t uid;
    darwin_process_ref requester;
    job *found;
} job_search;

typedef bool (*entry_visitor)(job_search *search, const char *path);

// Visits the entries of the guest directory `directory` whose names end in `suffix` until `visit` finds the job.
static bool directory_visit(job_search *search, const char *directory, const char *suffix, entry_visitor visit) {
    int fd = darwin_namespace_open(search->container, directory, O_RDONLY | O_DIRECTORY);
    if (fd < 0) {
        return false;
    }
    DIR *listing = fdopendir(fd);
    if (listing == nullptr) {
        close(fd);
        return false;
    }
    size_t suffix_length = strlen(suffix);
    for (struct dirent *entry = readdir(listing); entry != nullptr && search->found == nullptr;
         entry = readdir(listing)) {
        size_t length = strlen(entry->d_name);
        if (entry->d_name[0] == '.' || length <= suffix_length ||
            strcmp(entry->d_name + length - suffix_length, suffix) != 0) {
            continue;
        }
        char path[DARWIN_PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", directory, entry->d_name);
        visit(search, path);
    }
    closedir(listing);
    return search->found != nullptr;
}

static job *job_new(job_search *search, const char *label, job_domain domain) {
    job *definition = calloc(1, sizeof(*definition));
    definition->container = search->container;
    definition->label = strdup(label);
    definition->uid = domain == DOMAIN_SYSTEM ? 0 : search->uid;
    switch (domain) {
    case DOMAIN_SYSTEM:
        asprintf(&definition->key, "system/%s", label);
        break;
    case DOMAIN_USER:
        asprintf(&definition->key, "user/%u/%s", search->uid, label);
        break;
    case DOMAIN_PROCESS:
        asprintf(&definition->key, "pid/%llu/%s", (unsigned long long)search->requester.serial, label);
        definition->domain_owner = search->requester;
        break;
    }
    return definition;
}

static void names_add(const void *key, const void *value, void *context) {
    job *definition = context;
    char *name = cf_string(key);
    if (name == nullptr) {
        return;
    }
    definition->names = strings_append(definition->names, name);
    definition->name_count++;
    (void)value;
}

// A launchd.plist(5) of a job that advertises the name searched for.
static bool launchd_plist_visit(job_search *search, const char *path) {
    CFDictionaryRef list = plist_load(search->container, path);
    if (list == nullptr) {
        return false;
    }
    CFTypeRef services = dictionary_value(list, "MachServices", CFDictionaryGetTypeID());
    CFTypeRef disabled = dictionary_value(list, "Disabled", CFBooleanGetTypeID());
    char *label = dictionary_string(list, "Label");
    CFStringRef name = CFStringCreateWithCString(nullptr, search->name, kCFStringEncodingUTF8);
    bool matches = services != nullptr && label != nullptr && CFDictionaryContainsKey(services, name) &&
                   (disabled == nullptr || !CFBooleanGetValue(disabled));
    CFRelease(name);
    job *definition = matches ? job_new(search, label, search->domain) : nullptr;
    free(label);
    if (definition == nullptr) {
        CFRelease(list);
        return false;
    }
    CFDictionaryApplyFunction(services, names_add, definition);
    CFTypeRef arguments = dictionary_value(list, "ProgramArguments", CFArrayGetTypeID());
    for (CFIndex index = 0; arguments != nullptr && index < CFArrayGetCount(arguments); ++index) {
        char *argument = cf_string(CFArrayGetValueAtIndex(arguments, index));
        definition->argv = strings_append(definition->argv, argument != nullptr ? argument : strdup(""));
    }
    definition->path = dictionary_string(list, "Program");
    if (definition->path == nullptr && definition->argv != nullptr) {
        definition->path = strdup(definition->argv[0]);
    }
    if (definition->argv == nullptr && definition->path != nullptr) {
        definition->argv = strings_append(nullptr, strdup(definition->path));
    }
    definition->environment = environment_of(list);
    definition->directory = dictionary_string(list, "WorkingDirectory");
    definition->stdio[0] = dictionary_string(list, "StandardInPath");
    definition->stdio[1] = dictionary_string(list, "StandardOutPath");
    definition->stdio[2] = dictionary_string(list, "StandardErrorPath");
    definition->user = dictionary_string(list, "UserName");
    CFRelease(list);
    if (definition->path == nullptr) {
        job_free(definition);
        return false;
    }
    search->found = definition;
    return true;
}

// An XPC service bundle whose identifier is the name searched for.
static bool service_bundle_visit(job_search *search, const char *path) {
    char info_path[DARWIN_PATH_MAX];
    snprintf(info_path, sizeof(info_path), "%s/Contents/Info.plist", path);
    CFDictionaryRef info = plist_load(search->container, info_path);
    if (info == nullptr) {
        return false;
    }
    char *identifier = dictionary_string(info, "CFBundleIdentifier");
    char *executable = dictionary_string(info, "CFBundleExecutable");
    job *definition = nullptr;
    if (identifier != nullptr && executable != nullptr && strcmp(identifier, search->name) == 0) {
        CFTypeRef service = dictionary_value(info, "XPCService", CFDictionaryGetTypeID());
        char *type = dictionary_string(service, "ServiceType");
        job_domain domain = type == nullptr || strcmp(type, "Application") == 0 ? DOMAIN_PROCESS
                            : strcmp(type, "User") == 0                         ? DOMAIN_USER
                                                                                : DOMAIN_SYSTEM;
        free(type);
        definition = job_new(search, identifier, domain);
        definition->bundle = true;
        definition->names = strings_append(nullptr, strdup(identifier));
        definition->name_count = 1;
        asprintf(&definition->path, "%s/Contents/MacOS/%s", path, executable);
        definition->argv = strings_append(nullptr, strdup(definition->path));
        definition->environment = environment_of(service);
        search->found = definition;
    }
    free(identifier);
    free(executable);
    CFRelease(info);
    return definition != nullptr;
}

// The bundles in the XPC service namespace of the program `requester` runs: the bundle of its executable and the
// ones it added. A nullptr-terminated list.
static char **process_bundles(darwin_process_ref requester) {
    char **bundles = calloc(1, sizeof(char *));
    darwin_container *container = requester.container;
    pthread_mutex_lock(&container->lock);
    darwin_process *process = darwin_process_find_locked(container, requester.pid);
    if (process != nullptr && process->serial == requester.serial && process->domain != nullptr &&
        process->domain->main_image != nullptr) {
        // X/Contents/MacOS/Y
        const char *executable = process->domain->main_image->path;
        const char *name = strrchr(executable, '/');
        static const char marker[] = "/Contents/MacOS";
        size_t marker_length = sizeof(marker) - 1;
        if (name != nullptr && (size_t)(name - executable) > marker_length &&
            strncmp(name - marker_length, marker, marker_length) == 0) {
            bundles = strings_append(bundles, strndup(executable, (size_t)(name - executable) - marker_length));
        }
    }
    pthread_mutex_unlock(&container->lock);
    pthread_mutex_lock(&xpc_lock);
    for (registry *entry = registries; entry != nullptr; entry = entry->next) {
        if (entry->process.container == container && entry->process.serial == requester.serial) {
            bundles = strings_append(bundles, strdup(entry->bundle));
        }
    }
    pthread_mutex_unlock(&xpc_lock);
    return bundles;
}

// Finds the job that serves the name `target` looks up, in the order launchd searches the namespace of the
// requester: its XPC services, the agents of its user, the daemons. Returns a reference, or nullptr.
static job *job_lookup(const target *target) {
    job_search search = {.container = target->requester.container,
                         .name = target->name,
                         .uid = target->uid,
                         .requester = target->requester};
    if (!target->privileged) {
        search.domain = DOMAIN_PROCESS;
        char **bundles = process_bundles(target->requester);
        for (size_t index = 0; bundles[index] != nullptr && search.found == nullptr; ++index) {
            static const char *const directories[] = {"Contents/XPCServices", "XPCServices"};
            for (size_t kind = 0; kind < 2 && search.found == nullptr; ++kind) {
                char directory[DARWIN_PATH_MAX];
                snprintf(directory, sizeof(directory), "%s/%s", bundles[index], directories[kind]);
                directory_visit(&search, directory, ".xpc", service_bundle_visit);
            }
        }
        strings_free(bundles);
    }
    if (search.found == nullptr && !target->xpc_service && !target->privileged) {
        search.domain = DOMAIN_USER;
        char home[DARWIN_PATH_MAX];
        if (darwin_users_home(search.container, target->uid, home, nullptr)) {
            char agents[DARWIN_PATH_MAX];
            snprintf(agents, sizeof(agents), "%s/Library/LaunchAgents", home);
            directory_visit(&search, agents, ".plist", launchd_plist_visit);
        }
        if (search.found == nullptr) {
            directory_visit(&search, "/Library/LaunchAgents", ".plist", launchd_plist_visit);
        }
        if (search.found == nullptr) {
            directory_visit(&search, "/System/Library/LaunchAgents", ".plist", launchd_plist_visit);
        }
    }
    if (search.found == nullptr && !target->xpc_service) {
        search.domain = DOMAIN_SYSTEM;
        if (!directory_visit(&search, "/Library/LaunchDaemons", ".plist", launchd_plist_visit)) {
            directory_visit(&search, "/System/Library/LaunchDaemons", ".plist", launchd_plist_visit);
        }
    }
    return search.found == nullptr ? nullptr : job_install(search.found);
}

// The job whose instance is the current program and that serves `name`, or any bundle job for nullptr. Returns a
// reference, or nullptr.
static job *job_of_current(const char *name) {
    darwin_process_ref current = darwin_context_current();
    pthread_mutex_lock(&xpc_lock);
    job *found = nullptr;
    for (job *candidate = jobs; candidate != nullptr && found == nullptr; candidate = candidate->next) {
        if (candidate->container == current.container && candidate->pid == current.pid &&
            (name == nullptr ? candidate->bundle : job_serves(candidate, name))) {
            found = candidate;
            found->refs++;
        }
    }
    pthread_mutex_unlock(&xpc_lock);
    return found;
}

static void job_started(void *context, pid_t pid) {
    job *job = context;
    pthread_mutex_lock(&xpc_lock);
    job->pid = pid;
    job->refs++;
    pthread_mutex_unlock(&xpc_lock);
}

static char **environment_build(const job *job, const char *user, const char *home, const char *shell) {
    char **environment = strings_append(nullptr, strdup("PATH=/usr/bin:/bin:/usr/sbin:/sbin"));
    char *variable;
    if (home != nullptr) {
        asprintf(&variable, "HOME=%s", home);
        environment = strings_append(environment, variable);
    }
    if (user != nullptr) {
        asprintf(&variable, "USER=%s", user);
        environment = strings_append(environment, variable);
        asprintf(&variable, "LOGNAME=%s", user);
        environment = strings_append(environment, variable);
    }
    if (shell != nullptr) {
        asprintf(&variable, "SHELL=%s", shell);
        environment = strings_append(environment, variable);
    }
    asprintf(&variable, "XPC_SERVICE_NAME=%s", job->label);
    environment = strings_append(environment, variable);
    environment = strings_append(environment, strdup("XPC_FLAGS=0x0"));
    for (size_t index = 0; job->environment[index] != nullptr; ++index) {
        environment = strings_append(environment, strdup(job->environment[index]));
    }
    return environment;
}

// Starts the instance of `job`, which the caller holds, unless it runs. Returns its pid, or 0 when it did not start.
static pid_t job_start(job *job) {
    pthread_mutex_lock(&xpc_lock);
    while (job->starting) {
        pthread_cond_wait(&xpc_cond, &xpc_lock);
    }
    pid_t pid = job->pid;
    job->starting = pid == 0;
    pthread_mutex_unlock(&xpc_lock);
    if (pid != 0) {
        return pid;
    }
    darwin_container *container = job->container;
    char name[256] = "";
    darwin_cred *cred = nullptr;
    if (job->user != nullptr) {
        strlcpy(name, job->user, sizeof(name));
        cred = darwin_users_login(container, name);
    } else if (darwin_users_name(container, job->uid, name, sizeof(name))) {
        cred = darwin_users_login(container, name);
    } else {
        gid_t group = job->uid == 0 ? 0 : DARWIN_DATA_GROUP;
        cred = darwin_cred_create(job->uid, &group, 1);
    }
    if (cred == nullptr) {
        darwin_log("launchd: %s: no such user %s\n", job->label, name);
    } else {
        char home[DARWIN_PATH_MAX];
        char shell[DARWIN_PATH_MAX];
        bool has_home = darwin_users_home(container, cred->uid, home, shell);
        char **environment = environment_build(job, name[0] == '\0' ? nullptr : name, has_home ? home : nullptr,
                                               has_home && shell[0] != '\0' ? shell : nullptr);
        darwin_launch launch = {
            .path = job->path,
            .argv = job->argv,
            .envp = environment,
            .directory = job->directory != nullptr ? job->directory : "/",
            .stdio = {job->stdio[0] != nullptr ? job->stdio[0] : "/dev/null",
                      job->stdio[1] != nullptr ? job->stdio[1] : "/dev/null",
                      job->stdio[2] != nullptr ? job->stdio[2] : "/dev/null"},
        };
        char *message = nullptr;
        int error = darwin_process_launch(container, cred, &launch, job_started, job, &message);
        if (error != 0) {
            darwin_log("launchd: %s: %s\n", job->label, message != nullptr ? message : strerror(error));
        }
        free(message);
        strings_free(environment);
        pthread_mutex_lock(&xpc_lock);
        if (error != 0 && job->pid != 0) {
            job->pid = 0;
            job->refs--;
        }
        pid = job->pid;
        pthread_mutex_unlock(&xpc_lock);
    }
    pthread_mutex_lock(&xpc_lock);
    job->starting = false;
    pthread_cond_broadcast(&xpc_cond);
    pthread_mutex_unlock(&xpc_lock);
    return pid;
}

// MARK: - Connections

static void conn_destroy(void *raw);

static conn *conn_retain_locked(conn *c) {
    c->refs++;
    return c;
}

static void conn_release_locked(conn *c) {
    if (--c->refs != 0) {
        return;
    }
    for (conn **link = &connections; *link != nullptr; link = &(*link)->next) {
        if (*link == c) {
            *link = c->next;
            break;
        }
    }
    dispatch_async_f(host_queue, c, conn_destroy);
}

static void conn_release(conn *c) {
    pthread_mutex_lock(&xpc_lock);
    conn_release_locked(c);
    pthread_mutex_unlock(&xpc_lock);
}

static void target_clear(target *target) {
    free(target->name);
    if (target->listener != nullptr) {
        conn_release(target->listener);
    }
    *target = (struct target){};
}

static void block_release_in(void *block) {
    Block_release(block);
}

typedef struct {
    darwin_process_ref owner;
    xpc_finalizer_t finalizer;
    void *context;
} finalize_item;

static void finalize_in(void *raw) {
    finalize_item *item = raw;
    darwin_guest_call_function(darwin_guest_function((const void *)item->finalizer), item->context);
}

static void finalize_run(void *raw) {
    finalize_item *item = raw;
    darwin_dispatch_run(item->owner, finalize_in, item);
    free(item);
}

// Frees a record no one refers to any more, whose queues are open.
static void conn_destroy(void *raw) {
    conn *c = raw;
    if (c->handler != nullptr) {
        darwin_context_run(c->owner, block_release_in, c->handler);
    }
    if (c->finalizer != nullptr) {
        finalize_item *item = malloc(sizeof(*item));
        *item = (finalize_item){c->owner, c->finalizer, c->context};
        dispatch_async_f(c->queue, item, finalize_run);
    }
    dispatch_release(c->queue);
    dispatch_release(c->send_queue);
    target_clear(&c->target);
    pthread_mutex_lock(&xpc_lock);
    if (c->job != nullptr) {
        job_release_locked(c->job);
    }
    pthread_mutex_unlock(&xpc_lock);
    if (c->remote.entitlements != nullptr) {
        xpc_release(c->remote.entitlements);
    }
    free(c->name);
    free(c->service);
    free(c->invalidation);
    free(c);
}

// Lets the queues of `c`, whose events no longer run, drain.
static void queues_open_locked(conn *c) {
    if (!c->activated) {
        c->activated = true;
        dispatch_activate(c->queue);
        dispatch_activate(c->send_queue);
    }
    for (; c->suspends > 0; c->suspends--) {
        dispatch_resume(c->queue);
        dispatch_resume(c->send_queue);
    }
}

static void end_locked(conn *c, xpc_object_t error, const char *reason);

static void runtime_ref_drop_locked(conn *c) {
    if (c->runtime_ref != nullptr) {
        release_later(c->runtime_ref);
        c->runtime_ref = nullptr;
    }
}

// The object of `c` is gone: it ends without events.
static void conn_object_gone(void *raw) {
    conn *c = raw;
    pthread_mutex_lock(&xpc_lock);
    c->object = nullptr;
    c->closed = true;
    if (!c->ended) {
        end_locked(c, ERROR_INVALID, "Connection released");
    }
    queues_open_locked(c);
    conn_release_locked(c);
    pthread_mutex_unlock(&xpc_lock);
}

static void host_event(xpc_object_t event) {
    (void)event;
}

// A new record of the program `owner`, which its object holds.
static conn *conn_create(conn_role role, darwin_process_ref owner, const char *name) {
    pthread_once(&xpc_once, xpc_global_init);
    conn *c = calloc(1, sizeof(*c));
    c->refs = 1;
    c->role = role;
    c->owner = owner;
    c->name = name == nullptr ? nullptr : strdup(name);
    char label[256];
    snprintf(label, sizeof(label), "com.apple.xpc.connection.%s", name != nullptr ? name : "anonymous");
    dispatch_queue_attr_t inactive = dispatch_queue_attr_make_initially_inactive(DISPATCH_QUEUE_SERIAL);
    c->queue = dispatch_queue_create(label, inactive);
    c->send_queue = dispatch_queue_create(label, inactive);
    c->object = xpc_connection_create(nullptr, host_queue);
    xpc_connection_set_event_handler(c->object, ^(xpc_object_t event) {
      host_event(event);
    });
    xpc_connection_activate(c->object);
    attach(c->object, ATTACH_CONNECTION, c, conn_object_gone);
    pthread_mutex_lock(&xpc_lock);
    c->next = connections;
    connections = c;
    pthread_mutex_unlock(&xpc_lock);
    return c;
}

static conn *conn_of(xpc_object_t object) {
    conn *c = object == nullptr ? nullptr : attached(object, ATTACH_CONNECTION);
    if (c == nullptr) {
        client_bug("Given object not of required type.");
    }
    return c;
}

// MARK: - Events

typedef enum : uint8_t {
    EVENT_MESSAGE,
    // A new peer for a listener.
    EVENT_CONNECTION,
    // An error after which the connection stays usable.
    EVENT_ERROR,
    // The last event of the connection.
    EVENT_FINAL,
    EVENT_BARRIER,
} event_kind;

typedef struct {
    conn *conn;
    event_kind kind;
    xpc_object_t object;
    void *block;
    bool handled;
} event;

// Runs in the owner of the connection.
static void event_invoke(void *raw) {
    event *e = raw;
    conn *c = e->conn;
    if (e->kind == EVENT_BARRIER) {
        ((dispatch_block_t)e->block)();
        Block_release(e->block);
        e->block = nullptr;
        return;
    }
    void *block = nullptr;
    void *finished = nullptr;
    connection_handler function = nullptr;
    xpc_connection_t runtime_ref = nullptr;
    pthread_mutex_lock(&xpc_lock);
    bool live = !c->closed && !c->finished;
    switch (e->kind) {
    case EVENT_MESSAGE:
    case EVENT_CONNECTION:
        live = live && !c->cancelled;
        function = live ? c->function : nullptr;
        block = live && function == nullptr && c->handler != nullptr ? Block_copy(c->handler) : nullptr;
        break;
    case EVENT_ERROR:
        block = live && c->function == nullptr && c->handler != nullptr ? Block_copy(c->handler) : nullptr;
        break;
    case EVENT_FINAL:
        if (!c->finished) {
            c->finished = true;
            finished = c->handler;
            c->handler = nullptr;
            runtime_ref = c->runtime_ref;
            c->runtime_ref = nullptr;
            block = live && c->function == nullptr && finished != nullptr ? Block_copy(finished) : nullptr;
        }
        break;
    case EVENT_BARRIER:
        break;
    }
    pthread_mutex_unlock(&xpc_lock);
    if (function != nullptr) {
        DARWIN_GUEST_CALL(void (*)(void *, xpc_object_t))(darwin_guest_function((const void *)function), e->object);
        e->handled = true;
    } else if (block != nullptr) {
        DARWIN_GUEST_CALL(void (*)(const void *, const void *, xpc_object_t))(darwin_block_function(block), block,
                                                                              e->object);
        Block_release(block);
        e->handled = true;
    }
    if (finished != nullptr) {
        Block_release(finished);
    }
    if (runtime_ref != nullptr) {
        xpc_release(runtime_ref);
    }
}

static void peer_refuse(conn *p);

static void event_run(void *raw) {
    event *e = raw;
    pthread_mutex_lock(&xpc_lock);
    darwin_process_ref owner = e->conn->owner;
    pthread_mutex_unlock(&xpc_lock);
    darwin_dispatch_run(owner, event_invoke, e);
    if (e->kind == EVENT_CONNECTION && !e->handled) {
        peer_refuse(attached(e->object, ATTACH_CONNECTION));
    }
    if (e->object != nullptr) {
        xpc_release(e->object);
    }
    conn_release(e->conn);
    free(e);
}

// Queues an event for `c`, which takes `object`.
static void event_post_locked(conn *c, event_kind kind, xpc_object_t object, void *block) {
    event *e = malloc(sizeof(*e));
    *e = (event){.conn = conn_retain_locked(c), .kind = kind, .object = object, .block = block};
    dispatch_async_f(c->queue, e, event_run);
}

// MARK: - Replies

static void reply_free(void *raw) {
    reply *r = raw;
    if (r->handler != nullptr) {
        darwin_context_run(r->owner, block_release_in, r->handler);
    }
    if (r->result != nullptr) {
        xpc_release(r->result);
    }
    if (r->keep != nullptr) {
        xpc_release(r->keep);
    }
    if (r->queue != nullptr) {
        dispatch_release(r->queue);
    }
    if (r->conn != nullptr) {
        conn_release(r->conn);
    }
    free(r);
}

static void reply_release_locked(reply *r) {
    if (--r->refs == 0) {
        dispatch_async_f(host_queue, r, reply_free);
    }
}

static void reply_release(void *raw) {
    pthread_mutex_lock(&xpc_lock);
    reply_release_locked(raw);
    pthread_mutex_unlock(&xpc_lock);
}

static void reply_invoke(void *raw) {
    reply *r = raw;
    DARWIN_GUEST_CALL(void (*)(const void *, const void *, xpc_object_t))(darwin_block_function(r->handler), r->handler,
                                                                          r->result);
    Block_release(r->handler);
    r->handler = nullptr;
}

static void reply_run(void *raw) {
    reply *r = raw;
    darwin_dispatch_run(r->owner, reply_invoke, r);
    reply_release(r);
}

// Completes `r` with `result`, which it takes.
static void reply_complete_locked(reply *r, xpc_object_t result) {
    if (r->done) {
        xpc_release(result);
        return;
    }
    r->done = true;
    r->result = result;
    if (r->conn != nullptr) {
        for (reply **link = &r->conn->replies; *link != nullptr; link = &(*link)->next) {
            if (*link == r) {
                *link = r->next;
                reply_release_locked(r);
                break;
            }
        }
    }
    if (r->queue == nullptr) {
        atomic_store_explicit(&r->finished, true, memory_order_release);
        if (r->waiter != nullptr) {
            darwin_thread_wake(r->waiter);
        }
    } else {
        r->refs++;
        dispatch_async_f(r->queue, r, reply_run);
    }
}

static void replies_fail_locked(conn *c, xpc_object_t error) {
    while (c->replies != nullptr) {
        reply_complete_locked(c->replies, error);
    }
}

// MARK: - Connection state

// The other end of `c` went away: a client of a service may send again and reach a new instance, any other
// connection is invalid.
static void peer_gone_locked(conn *c) {
    if (c->role == ROLE_CLIENT && c->target.kind == TARGET_SERVICE) {
        replies_fail_locked(c, ERROR_INTERRUPTED);
        if (!c->closed) {
            event_post_locked(c, EVENT_ERROR, ERROR_INTERRUPTED, nullptr);
        }
        return;
    }
    end_locked(c, ERROR_INVALID, "Peer went away");
}

// Ends `c`: nothing leaves or arrives any more, its replies fail with `error`, its other end learns, and unless it is
// closed its handler gets `error` last.
static void end_locked(conn *c, xpc_object_t error, const char *reason) {
    c->ended = true;
    if (c->invalidation == nullptr) {
        c->invalidation = strdup(reason);
    }
    if (!c->closed) {
        event_post_locked(c, EVENT_FINAL, error, nullptr);
    } else {
        runtime_ref_drop_locked(c);
    }
    replies_fail_locked(c, error);
    conn *peer = c->peer;
    if (peer != nullptr) {
        c->peer = nullptr;
        peer->peer = nullptr;
        peer_gone_locked(peer);
        conn_release_locked(peer);
        conn_release_locked(c);
    }
}

// A peer its listener did not take.
static void peer_refuse(conn *p) {
    pthread_mutex_lock(&xpc_lock);
    if (!p->activated) {
        p->cancelled = true;
        if (!p->ended) {
            end_locked(p, ERROR_INVALID, "Connection refused by the listener");
        }
        runtime_ref_drop_locked(p);
    }
    pthread_mutex_unlock(&xpc_lock);
}

// Hands the new peer `p` to the listener `l`.
static void offer_locked(conn *l, conn *p) {
    p->pending = false;
    p->owner = l->owner;
    darwin_dispatch_target_root(p->queue, p->owner);
    event_post_locked(l, EVENT_CONNECTION, xpc_retain(p->object), nullptr);
}

static bool listening_locked(const conn *l) {
    return l->activated && !l->ended && !l->closed;
}

// Links the client `c` to a new peer in the process `server`, recording the identities of both ends. Returns the peer
// with the lock held, or nullptr when the server is gone.
static conn *link_create(conn *c, darwin_container *container, pid_t server, const char *name) {
    identity client = {};
    identity host = {};
    if (!identity_of(container, server, &host)) {
        return nullptr;
    }
    identity_of(container, c->owner.pid, &client);
    conn *p = conn_create(ROLE_PEER, (darwin_process_ref){container, host.pid, host.serial}, name);
    p->runtime_ref = p->object;
    pthread_mutex_lock(&xpc_lock);
    p->has_remote = true;
    p->remote = client;
    if (c->remote.entitlements != nullptr) {
        release_later(c->remote.entitlements);
    }
    c->has_remote = true;
    c->remote = host;
    c->peer = conn_retain_locked(p);
    p->peer = conn_retain_locked(c);
    return p;
}

// Connects the client `c` to its listener. Returns nullptr, or the error the attempt ended with.
static xpc_object_t connect(conn *c) {
    pthread_mutex_lock(&xpc_lock);
    conn *l = c->target.listener;
    job *job = c->job;
    if (c->target.kind == TARGET_LISTENER && listening_locked(l)) {
        darwin_process_ref owner = l->owner;
        pthread_mutex_unlock(&xpc_lock);
        conn *p = link_create(c, owner.container, owner.pid, l->name);
        if (p == nullptr) {
            pthread_mutex_lock(&xpc_lock);
        } else if (listening_locked(l) && !c->ended) {
            offer_locked(l, p);
            pthread_mutex_unlock(&xpc_lock);
            return nullptr;
        } else {
            p->closed = true;
            end_locked(p, ERROR_INVALID, "Listener went away");
            queues_open_locked(p);
        }
    }
    if (c->target.kind != TARGET_SERVICE || job == nullptr) {
        if (!c->ended) {
            end_locked(c, ERROR_INVALID, "Listener went away");
        }
        pthread_mutex_unlock(&xpc_lock);
        return ERROR_INVALID;
    }
    pthread_mutex_unlock(&xpc_lock);
    pid_t pid = job_start(job);
    conn *p = pid == 0 ? nullptr : link_create(c, job->container, pid, c->target.name);
    if (p == nullptr) {
        pthread_mutex_lock(&xpc_lock);
        peer_gone_locked(c);
        pthread_mutex_unlock(&xpc_lock);
        return ERROR_INTERRUPTED;
    }
    p->job = job;
    job->refs++;
    p->service = strdup(c->target.name);
    p->pending = true;
    if (c->ended || job->pid != pid) {
        p->closed = true;
        end_locked(p, ERROR_INVALID, "Service exited");
        queues_open_locked(p);
        pthread_mutex_unlock(&xpc_lock);
        return c->ended ? ERROR_INVALID : ERROR_INTERRUPTED;
    }
    for (conn *candidate = connections; candidate != nullptr; candidate = candidate->next) {
        if (candidate->role == ROLE_LISTENER && candidate->job == job && listening_locked(candidate) &&
            strcmp(candidate->name, p->service) == 0) {
            offer_locked(candidate, p);
            break;
        }
    }
    pthread_mutex_unlock(&xpc_lock);
    return nullptr;
}

// MARK: - Messages

static void message_info_release(void *raw) {
    message_info *info = raw;
    xpc_release(info->connection);
    if (info->request != nullptr) {
        reply_release(info->request);
    }
    if (info->answers != nullptr) {
        reply_release(info->answers);
    }
    free(info);
}

static xpc_endpoint_t endpoint_create(conn *c);

// A copy of `object` whose containers are new and whose other values, being immutable, are shared, so that
// descriptors and endpoints keep their attachments. A message carries connections as endpoints.
static xpc_object_t value_copy(xpc_object_t object, bool message) {
    xpc_type_t type = xpc_get_type(object);
    if (type == XPC_TYPE_DICTIONARY) {
        xpc_object_t copy = xpc_dictionary_create(nullptr, nullptr, 0);
        xpc_dictionary_apply(object, ^bool(const char *key, xpc_object_t value) {
          xpc_object_t element = value_copy(value, message);
          xpc_dictionary_set_value(copy, key, element);
          xpc_release(element);
          return true;
        });
        return copy;
    }
    if (type == XPC_TYPE_ARRAY) {
        xpc_object_t copy = xpc_array_create(nullptr, 0);
        xpc_array_apply(object, ^bool(size_t index, xpc_object_t value) {
          (void)index;
          xpc_object_t element = value_copy(value, message);
          xpc_array_append_value(copy, element);
          xpc_release(element);
          return true;
        });
        return copy;
    }
    if (type == XPC_TYPE_CONNECTION && message) {
        return endpoint_create(conn_of(object));
    }
    return xpc_retain(object);
}

typedef struct {
    conn *conn;
    xpc_object_t message;
    reply *reply;
    // The request that `message`, a reply, answers.
    reply *answers;
    dispatch_block_t barrier;
} send_item;

static void send_transmit(send_item *item) {
    conn *c = item->conn;
    reply *r = item->reply;
    pthread_mutex_lock(&xpc_lock);
    bool connecting = !c->ended && c->peer == nullptr && c->role == ROLE_CLIENT;
    pthread_mutex_unlock(&xpc_lock);
    xpc_object_t error = connecting ? connect(c) : nullptr;
    pthread_mutex_lock(&xpc_lock);
    conn *p = c->ended ? nullptr : c->peer;
    if (p == nullptr || error != nullptr) {
        if (r != nullptr) {
            reply_complete_locked(r, error != nullptr ? error
                                  : c->role == ROLE_CLIENT && c->target.kind == TARGET_SERVICE && !c->ended
                                      ? ERROR_INTERRUPTED
                                      : ERROR_INVALID);
        }
        pthread_mutex_unlock(&xpc_lock);
        return;
    }
    message_info *info = calloc(1, sizeof(*info));
    info->connection = xpc_retain(p->object);
    if (r != nullptr) {
        r->conn = conn_retain_locked(c);
        r->refs += 2;
        r->next = c->replies;
        c->replies = r;
        info->request = r;
    }
    conn_retain_locked(p);
    pthread_mutex_unlock(&xpc_lock);
    attach(item->message, ATTACH_MESSAGE, info, message_info_release);
    pthread_mutex_lock(&xpc_lock);
    if (!p->ended) {
        event_post_locked(p, EVENT_MESSAGE, xpc_retain(item->message), nullptr);
    }
    conn_release_locked(p);
    pthread_mutex_unlock(&xpc_lock);
}

// Delivers `item->message`, a reply, to the request it answers.
static void send_answer(send_item *item) {
    reply *r = item->answers;
    pthread_mutex_lock(&xpc_lock);
    xpc_connection_t connection = r->done || r->conn == nullptr || r->conn->object == nullptr
                                      ? nullptr
                                      : xpc_retain(r->conn->object);
    pthread_mutex_unlock(&xpc_lock);
    if (connection == nullptr) {
        return;
    }
    message_info *info = calloc(1, sizeof(*info));
    info->connection = connection;
    attach(item->message, ATTACH_MESSAGE, info, message_info_release);
    pthread_mutex_lock(&xpc_lock);
    reply_complete_locked(r, xpc_retain(item->message));
    pthread_mutex_unlock(&xpc_lock);
}

static void send_run(void *raw) {
    send_item *item = raw;
    if (item->barrier != nullptr) {
        pthread_mutex_lock(&xpc_lock);
        event_post_locked(item->conn, EVENT_BARRIER, nullptr, item->barrier);
        pthread_mutex_unlock(&xpc_lock);
    } else if (item->answers != nullptr) {
        send_answer(item);
        reply_release(item->answers);
    } else {
        send_transmit(item);
    }
    if (item->reply != nullptr) {
        reply_release(item->reply);
    }
    if (item->message != nullptr) {
        xpc_release(item->message);
    }
    conn_release(item->conn);
    free(item);
}

static void send_post(conn *c, send_item *item) {
    pthread_mutex_lock(&xpc_lock);
    item->conn = conn_retain_locked(c);
    dispatch_async_f(c->send_queue, item, send_run);
    pthread_mutex_unlock(&xpc_lock);
}

// Queues `message`, a dictionary, to leave over `c`; a reply created for a request goes to that request.
static void send_message(conn *c, xpc_object_t message, reply *r) {
    if (c->role == ROLE_LISTENER) {
        client_bug("Cannot send messages on a listener connection.");
    }
    if (xpc_get_type(message) != XPC_TYPE_DICTIONARY) {
        client_bug("Message must be a dictionary.");
    }
    send_item *item = calloc(1, sizeof(*item));
    item->message = value_copy(message, true);
    item->reply = r;
    message_info *info = attached(message, ATTACH_MESSAGE);
    if (info != nullptr && r == nullptr) {
        pthread_mutex_lock(&xpc_lock);
        item->answers = info->answers;
        info->answers = nullptr;
        pthread_mutex_unlock(&xpc_lock);
    }
    send_post(c, item);
}

// MARK: - Endpoints

static void target_free(void *raw) {
    target_clear(raw);
    free(raw);
}

static xpc_endpoint_t endpoint_create(conn *c) {
    xpc_endpoint_t endpoint = xpc_endpoint_create(c->object);
    target *t = calloc(1, sizeof(*t));
    pthread_mutex_lock(&xpc_lock);
    if (c->role == ROLE_LISTENER) {
        t->kind = TARGET_LISTENER;
        t->listener = conn_retain_locked(c);
    } else if (c->role == ROLE_CLIENT) {
        *t = c->target;
        t->name = c->target.name == nullptr ? nullptr : strdup(c->target.name);
        if (t->listener != nullptr) {
            conn_retain_locked(t->listener);
        }
    }
    pthread_mutex_unlock(&xpc_lock);
    attach(endpoint, ATTACH_ENDPOINT, t, target_free);
    return endpoint;
}

// MARK: - Program lifetime

void darwin_xpc_program_end(darwin_process *process, bool exiting) {
    darwin_container *container = process->container;
    pthread_mutex_lock(&xpc_lock);
    for (conn *c = connections; c != nullptr; c = c->next) {
        if (c->owner.container != container || c->owner.pid != process->pid || c->closed || (c->pending && !exiting)) {
            continue;
        }
        c->closed = true;
        if (!c->ended) {
            end_locked(c, ERROR_INVALID, "Process exited");
        }
        runtime_ref_drop_locked(c);
        queues_open_locked(c);
    }
    pid_t *instances = nullptr;
    size_t instance_count = 0;
    for (job **link = &jobs; *link != nullptr;) {
        job *j = *link;
        if (exiting && j->container == container && j->pid == process->pid) {
            j->pid = 0;
            if (--j->refs == 0) {
                *link = j->next;
                job_free(j);
                continue;
            }
        } else if (exiting && j->domain_owner.container == container && j->domain_owner.pid == process->pid &&
                   j->pid != 0) {
            // The XPC services of an application end with it.
            instances = realloc(instances, (instance_count + 1) * sizeof(pid_t));
            instances[instance_count++] = j->pid;
        }
        link = &j->next;
    }
    for (registry **link = &registries; *link != nullptr;) {
        registry *entry = *link;
        if (entry->process.container == container && entry->process.pid == process->pid) {
            *link = entry->next;
            free(entry->bundle);
            free(entry);
        } else {
            link = &entry->next;
        }
    }
    pthread_mutex_unlock(&xpc_lock);
    if (instance_count > 0) {
        pthread_mutex_lock(&container->lock);
        for (size_t index = 0; index < instance_count; ++index) {
            darwin_process *instance = darwin_process_find_locked(container, instances[index]);
            if (instance != nullptr) {
                darwin_signal_post_locked(instance, nullptr, SIGKILL);
            }
        }
        pthread_mutex_unlock(&container->lock);
    }
    free(instances);
}

// MARK: - Connection API

static conn *client_create(const char *name, dispatch_queue_t queue, bool xpc_service, bool privileged) {
    darwin_process_ref current = darwin_context_current();
    conn *c = conn_create(ROLE_CLIENT, current, name);
    dispatch_set_target_queue(c->queue, darwin_dispatch_queue_for(queue));
    c->target = (target){
        .kind = TARGET_SERVICE,
        .name = strdup(name),
        .xpc_service = xpc_service,
        .privileged = privileged,
        .requester = current,
        .uid = darwin_cred_current()->uid,
    };
    return c;
}

xpc_connection_t shim_xpc_connection_create(const char *name, dispatch_queue_t queue) {
    if (name == nullptr) {
        conn *c = conn_create(ROLE_LISTENER, darwin_context_current(), nullptr);
        dispatch_set_target_queue(c->queue, darwin_dispatch_queue_for(queue));
        return c->object;
    }
    return client_create(name, queue, true, false)->object;
}
DARWIN_SHIM(xpc_connection_create)

xpc_connection_t shim_xpc_connection_create_mach_service(const char *name, dispatch_queue_t queue, uint64_t flags) {
    if ((flags & MACH_SERVICE_LISTENER) != 0) {
        conn *c = conn_create(ROLE_LISTENER, darwin_context_current(), name);
        dispatch_set_target_queue(c->queue, darwin_dispatch_queue_for(queue));
        return c->object;
    }
    return client_create(name, queue, false, (flags & MACH_SERVICE_PRIVILEGED) != 0)->object;
}
DARWIN_SHIM(xpc_connection_create_mach_service)

xpc_connection_t shim_xpc_connection_create_from_endpoint(xpc_endpoint_t endpoint) {
    target *t = attached(endpoint, ATTACH_ENDPOINT);
    conn *c = conn_create(ROLE_CLIENT, darwin_context_current(), nullptr);
    dispatch_set_target_queue(c->queue, darwin_dispatch_queue_for(nullptr));
    if (t != nullptr) {
        pthread_mutex_lock(&xpc_lock);
        c->target = *t;
        c->target.name = t->name == nullptr ? nullptr : strdup(t->name);
        if (t->listener != nullptr) {
            conn_retain_locked(t->listener);
        }
        if (t->listener != nullptr && t->listener->name != nullptr) {
            c->name = strdup(t->listener->name);
        } else if (t->name != nullptr) {
            c->name = strdup(t->name);
        }
        pthread_mutex_unlock(&xpc_lock);
    }
    return c->object;
}
DARWIN_SHIM(xpc_connection_create_from_endpoint)

xpc_endpoint_t shim_xpc_endpoint_create(xpc_connection_t connection) {
    return endpoint_create(conn_of(connection));
}
DARWIN_SHIM(xpc_endpoint_create)

void shim_xpc_connection_set_target_queue(xpc_connection_t connection, dispatch_queue_t queue) {
    conn *c = conn_of(connection);
    if (c->activated) {
        client_bug("Attempt to set the target queue of an activated connection.");
    }
    dispatch_set_target_queue(c->queue, darwin_dispatch_queue_for(queue));
}
DARWIN_SHIM(xpc_connection_set_target_queue)

void shim_xpc_connection_set_event_handler(xpc_connection_t connection, xpc_handler_t handler) {
    conn *c = conn_of(connection);
    void *copy = Block_copy(handler);
    pthread_mutex_lock(&xpc_lock);
    void *old = c->handler;
    if (c->finished) {
        old = copy;
    } else {
        c->handler = copy;
    }
    pthread_mutex_unlock(&xpc_lock);
    if (old != nullptr) {
        Block_release(old);
    }
}
DARWIN_SHIM(xpc_connection_set_event_handler)

static void activate(conn *c) {
    pthread_mutex_lock(&xpc_lock);
    bool first = !c->activated;
    c->activated = true;
    pthread_mutex_unlock(&xpc_lock);
    if (!first) {
        return;
    }
    job *job = nullptr;
    if (c->role == ROLE_CLIENT && c->target.kind == TARGET_SERVICE) {
        job = job_lookup(&c->target);
    } else if (c->role == ROLE_LISTENER && c->name != nullptr) {
        job = job_of_current(c->name);
    }
    pthread_mutex_lock(&xpc_lock);
    c->job = job;
    bool unknown = (c->role == ROLE_CLIENT && ((c->target.kind == TARGET_SERVICE && job == nullptr) ||
                                               c->target.kind == TARGET_NONE)) ||
                   (c->role == ROLE_LISTENER && c->name != nullptr && job == nullptr);
    if (unknown && !c->ended) {
        end_locked(c, ERROR_INVALID, "Service not found");
    }
    if (c->role == ROLE_LISTENER && job != nullptr && !c->ended) {
        for (conn *p = connections; p != nullptr; p = p->next) {
            if (p->role == ROLE_PEER && p->pending && p->job == job && !p->ended && strcmp(p->service, c->name) == 0) {
                offer_locked(c, p);
            }
        }
    }
    dispatch_activate(c->queue);
    dispatch_activate(c->send_queue);
    pthread_mutex_unlock(&xpc_lock);
}

void shim_xpc_connection_activate(xpc_connection_t connection) {
    activate(conn_of(connection));
}
DARWIN_SHIM(xpc_connection_activate)

void shim_xpc_connection_suspend(xpc_connection_t connection) {
    conn *c = conn_of(connection);
    pthread_mutex_lock(&xpc_lock);
    c->suspends++;
    dispatch_suspend(c->queue);
    dispatch_suspend(c->send_queue);
    pthread_mutex_unlock(&xpc_lock);
}
DARWIN_SHIM(xpc_connection_suspend)

void shim_xpc_connection_resume(xpc_connection_t connection) {
    conn *c = conn_of(connection);
    pthread_mutex_lock(&xpc_lock);
    bool activating = !c->activated && c->suspends == 0;
    if (!activating && c->suspends == 0) {
        pthread_mutex_unlock(&xpc_lock);
        client_bug("Over-resume of a connection.");
    }
    if (!activating) {
        c->suspends--;
        dispatch_resume(c->queue);
        dispatch_resume(c->send_queue);
    }
    pthread_mutex_unlock(&xpc_lock);
    if (activating) {
        activate(c);
    }
}
DARWIN_SHIM(xpc_connection_resume)

void shim_xpc_connection_send_message(xpc_connection_t connection, xpc_object_t message) {
    send_message(conn_of(connection), message, nullptr);
}
DARWIN_SHIM(xpc_connection_send_message)

void shim_xpc_connection_send_barrier(xpc_connection_t connection, dispatch_block_t barrier) {
    send_item *item = calloc(1, sizeof(*item));
    item->barrier = Block_copy(barrier);
    send_post(conn_of(connection), item);
}
DARWIN_SHIM(xpc_connection_send_barrier)

void shim_xpc_connection_send_message_with_reply(xpc_connection_t connection, xpc_object_t message,
                                                 dispatch_queue_t queue, xpc_handler_t handler) {
    conn *c = conn_of(connection);
    reply *r = calloc(1, sizeof(*r));
    r->refs = 1;
    r->owner = darwin_context_current();
    r->handler = Block_copy(handler);
    r->keep = xpc_retain(connection);
    r->queue = dispatch_queue_create("com.apple.xpc.reply", DISPATCH_QUEUE_SERIAL);
    dispatch_set_target_queue(r->queue, queue != nullptr ? darwin_dispatch_queue_for(queue) : c->queue);
    send_message(c, message, r);
}
DARWIN_SHIM(xpc_connection_send_message_with_reply)

// A thread that exits while it waits leaves its reply behind.
static void reply_abandon(void *raw) {
    reply *r = raw;
    pthread_mutex_lock(&xpc_lock);
    r->waiter = nullptr;
    reply_release_locked(r);
    pthread_mutex_unlock(&xpc_lock);
}

xpc_object_t shim_xpc_connection_send_message_with_reply_sync(xpc_connection_t connection, xpc_object_t message) {
    conn *c = conn_of(connection);
    reply *r = calloc(1, sizeof(*r));
    r->refs = 2;
    r->owner = darwin_context_current();
    r->waiter = darwin_thread_current();
    send_message(c, message, r);
    darwin_call_hold(r, reply_abandon);
    darwin_wait_flag(&r->finished);
    darwin_call_unhold(r);
    pthread_mutex_lock(&xpc_lock);
    r->waiter = nullptr;
    xpc_object_t result = r->result;
    r->result = nullptr;
    reply_release_locked(r);
    pthread_mutex_unlock(&xpc_lock);
    return result;
}
DARWIN_SHIM(xpc_connection_send_message_with_reply_sync)

void shim_xpc_connection_cancel(xpc_connection_t connection) {
    conn *c = conn_of(connection);
    pthread_mutex_lock(&xpc_lock);
    c->cancelled = true;
    if (!c->ended) {
        end_locked(c, ERROR_INVALID, "Connection cancelled");
    }
    if (!c->activated) {
        runtime_ref_drop_locked(c);
    }
    pthread_mutex_unlock(&xpc_lock);
}
DARWIN_SHIM(xpc_connection_cancel)

const char *shim_xpc_connection_get_name(xpc_connection_t connection) {
    return conn_of(connection)->name;
}
DARWIN_SHIM(xpc_connection_get_name)

static identity remote_of(xpc_connection_t connection) {
    conn *c = conn_of(connection);
    pthread_mutex_lock(&xpc_lock);
    identity remote = c->has_remote ? c->remote : (identity){.euid = (uid_t)-1, .egid = (gid_t)-1};
    pthread_mutex_unlock(&xpc_lock);
    return remote;
}

uid_t shim_xpc_connection_get_euid(xpc_connection_t connection) {
    return remote_of(connection).euid;
}
DARWIN_SHIM(xpc_connection_get_euid)

gid_t shim_xpc_connection_get_egid(xpc_connection_t connection) {
    return remote_of(connection).egid;
}
DARWIN_SHIM(xpc_connection_get_egid)

pid_t shim_xpc_connection_get_pid(xpc_connection_t connection) {
    return remote_of(connection).pid;
}
DARWIN_SHIM(xpc_connection_get_pid)

au_asid_t shim_xpc_connection_get_asid(xpc_connection_t connection) {
    return remote_of(connection).asid;
}
DARWIN_SHIM(xpc_connection_get_asid)

static void audit_token_fill(const identity *remote, audit_token_t *token) {
    *token = (audit_token_t){.val = {remote->auid, remote->euid, remote->egid, remote->ruid, remote->rgid,
                                     (unsigned)remote->pid, (unsigned)remote->asid, (unsigned)remote->serial}};
}

void shim_xpc_connection_get_audit_token(xpc_connection_t connection, audit_token_t *token) {
    identity remote = remote_of(connection);
    audit_token_fill(&remote, token);
}
DARWIN_SHIM(xpc_connection_get_audit_token)

xpc_object_t shim_xpc_connection_copy_entitlement_value(xpc_connection_t connection, const char *entitlement) {
    conn *c = conn_of(connection);
    pthread_mutex_lock(&xpc_lock);
    xpc_object_t value = c->has_remote && c->remote.entitlements != nullptr
                             ? xpc_dictionary_get_value(c->remote.entitlements, entitlement)
                             : nullptr;
    if (value != nullptr) {
        xpc_retain(value);
    }
    pthread_mutex_unlock(&xpc_lock);
    return value;
}
DARWIN_SHIM(xpc_connection_copy_entitlement_value)

void shim_xpc_connection_set_context(xpc_connection_t connection, void *context) {
    conn_of(connection)->context = context;
}
DARWIN_SHIM(xpc_connection_set_context)

void *shim_xpc_connection_get_context(xpc_connection_t connection) {
    return conn_of(connection)->context;
}
DARWIN_SHIM(xpc_connection_get_context)

void shim_xpc_connection_set_finalizer_f(xpc_connection_t connection, xpc_finalizer_t finalizer) {
    conn_of(connection)->finalizer = finalizer;
}
DARWIN_SHIM(xpc_connection_set_finalizer_f)

char *shim_xpc_connection_copy_invalidation_reason(xpc_connection_t connection) {
    conn *c = conn_of(connection);
    pthread_mutex_lock(&xpc_lock);
    char *reason = c->invalidation == nullptr ? nullptr : strdup(c->invalidation);
    pthread_mutex_unlock(&xpc_lock);
    return reason;
}
DARWIN_SHIM(xpc_connection_copy_invalidation_reason)

void shim_xpc_main(xpc_connection_handler_t handler) {
    job *job = job_of_current(nullptr);
    if (job == nullptr) {
        client_bug("xpc_main() called outside of an XPC service.");
    }
    conn *c = conn_create(ROLE_LISTENER, darwin_context_current(), job->label);
    dispatch_set_target_queue(c->queue, darwin_dispatch_queue_for(nullptr));
    c->function = (connection_handler)handler;
    pthread_mutex_lock(&xpc_lock);
    job_release_locked(job);
    pthread_mutex_unlock(&xpc_lock);
    activate(c);
    darwin_dispatch_main();
}
DARWIN_SHIM(xpc_main)

// libxpc asks launchd to bootstrap the services of the bundle into the domain of the process, with an option (0x1000)
// for flag bit 1 whose meaning launchd does not document; no other bit matters. The services are the same either way.
void shim_xpc_add_bundle(const char *path, int flags) {
    (void)flags;
    registry *entry = malloc(sizeof(*entry));
    entry->process = darwin_context_current();
    entry->bundle = strdup(path);
    pthread_mutex_lock(&xpc_lock);
    entry->next = registries;
    registries = entry;
    pthread_mutex_unlock(&xpc_lock);
}
DARWIN_SHIM(xpc_add_bundle)

// MARK: - Messages API

xpc_object_t shim_xpc_dictionary_create_reply(xpc_object_t original) {
    message_info *info = attached(original, ATTACH_MESSAGE);
    pthread_mutex_lock(&xpc_lock);
    reply *request = info == nullptr ? nullptr : info->request;
    if (request != nullptr) {
        info->request = nullptr;
    }
    pthread_mutex_unlock(&xpc_lock);
    if (request == nullptr) {
        return nullptr;
    }
    xpc_object_t dictionary = xpc_dictionary_create(nullptr, nullptr, 0);
    message_info *answer = calloc(1, sizeof(*answer));
    answer->connection = xpc_retain(info->connection);
    answer->answers = request;
    attach(dictionary, ATTACH_MESSAGE, answer, message_info_release);
    return dictionary;
}
DARWIN_SHIM(xpc_dictionary_create_reply)

xpc_connection_t shim_xpc_dictionary_get_remote_connection(xpc_object_t dictionary) {
    message_info *info = attached(dictionary, ATTACH_MESSAGE);
    return info == nullptr ? nullptr : info->connection;
}
DARWIN_SHIM(xpc_dictionary_get_remote_connection)

bool shim_xpc_dictionary_expects_reply(xpc_object_t dictionary) {
    message_info *info = attached(dictionary, ATTACH_MESSAGE);
    pthread_mutex_lock(&xpc_lock);
    bool expects = info != nullptr && info->request != nullptr;
    pthread_mutex_unlock(&xpc_lock);
    return expects;
}
DARWIN_SHIM(xpc_dictionary_expects_reply)

void shim_xpc_dictionary_get_audit_token(xpc_object_t dictionary, audit_token_t *token) {
    message_info *info = attached(dictionary, ATTACH_MESSAGE);
    identity remote = info == nullptr ? (identity){} : remote_of(info->connection);
    audit_token_fill(&remote, token);
}
DARWIN_SHIM(xpc_dictionary_get_audit_token)

static xpc_object_t connection_value(xpc_connection_t connection) {
    return endpoint_create(conn_of(connection));
}

static xpc_connection_t connection_from(xpc_object_t value) {
    if (value == nullptr) {
        return nullptr;
    }
    if (xpc_get_type(value) == XPC_TYPE_CONNECTION) {
        return xpc_retain(value);
    }
    if (xpc_get_type(value) != XPC_TYPE_ENDPOINT) {
        return nullptr;
    }
    return shim_xpc_connection_create_from_endpoint(value);
}

void shim_xpc_dictionary_set_connection(xpc_object_t dictionary, const char *key, xpc_connection_t connection) {
    xpc_object_t value = connection_value(connection);
    xpc_dictionary_set_value(dictionary, key, value);
    xpc_release(value);
}
DARWIN_SHIM(xpc_dictionary_set_connection)

xpc_connection_t shim_xpc_dictionary_create_connection(xpc_object_t dictionary, const char *key) {
    return connection_from(xpc_dictionary_get_value(dictionary, key));
}
DARWIN_SHIM(xpc_dictionary_create_connection)

void shim_xpc_array_set_connection(xpc_object_t array, size_t index, xpc_connection_t connection) {
    xpc_object_t value = connection_value(connection);
    xpc_array_set_value(array, index, value);
    xpc_release(value);
}
DARWIN_SHIM(xpc_array_set_connection)

xpc_connection_t shim_xpc_array_create_connection(xpc_object_t array, size_t index) {
    return connection_from(xpc_array_get_value(array, index));
}
DARWIN_SHIM(xpc_array_create_connection)

// MARK: - Descriptors

static void file_release(void *file) {
    darwin_file_release(file);
}

xpc_object_t shim_xpc_fd_create(int fd) {
    darwin_file *file = darwin_fd_get(darwin_process_current(), fd);
    if (file == nullptr) {
        return nullptr;
    }
    int host = file->fd >= 0 ? file->fd : open("/dev/null", O_RDONLY | O_CLOEXEC);
    xpc_object_t object = xpc_fd_create(host);
    if (file->fd < 0) {
        close(host);
    }
    if (object == nullptr) {
        darwin_file_release(file);
        return nullptr;
    }
    attach(object, ATTACH_FD, file, file_release);
    return object;
}
DARWIN_SHIM(xpc_fd_create)

int shim_xpc_fd_dup(xpc_object_t object) {
    darwin_file *file = attached(object, ATTACH_FD);
    if (file != nullptr) {
        file = darwin_file_retain(file);
    } else {
        int host = xpc_fd_dup(object);
        if (host < 0) {
            return -1;
        }
        file = darwin_file_create(host, fcntl(host, F_GETFL), nullptr);
    }
    return darwin_fd_install(darwin_process_current(), file, 0, false);
}
DARWIN_SHIM(xpc_fd_dup)

void shim_xpc_dictionary_set_fd(xpc_object_t dictionary, const char *key, int fd) {
    xpc_object_t value = shim_xpc_fd_create(fd);
    if (value != nullptr) {
        xpc_dictionary_set_value(dictionary, key, value);
        xpc_release(value);
    }
}
DARWIN_SHIM(xpc_dictionary_set_fd)

int shim_xpc_dictionary_dup_fd(xpc_object_t dictionary, const char *key) {
    xpc_object_t value = xpc_dictionary_get_value(dictionary, key);
    return value == nullptr || xpc_get_type(value) != XPC_TYPE_FD ? -1 : shim_xpc_fd_dup(value);
}
DARWIN_SHIM(xpc_dictionary_dup_fd)

void shim_xpc_array_set_fd(xpc_object_t array, size_t index, int fd) {
    xpc_object_t value = shim_xpc_fd_create(fd);
    if (value != nullptr) {
        xpc_array_set_value(array, index, value);
        xpc_release(value);
    }
}
DARWIN_SHIM(xpc_array_set_fd)

int shim_xpc_array_dup_fd(xpc_object_t array, size_t index) {
    xpc_object_t value = xpc_array_get_value(array, index);
    return value == nullptr || xpc_get_type(value) != XPC_TYPE_FD ? -1 : shim_xpc_fd_dup(value);
}
DARWIN_SHIM(xpc_array_dup_fd)

// MARK: - Objects

xpc_object_t shim_xpc_copy(xpc_object_t object) {
    return value_copy(object, false);
}
DARWIN_SHIM(xpc_copy)

char *shim_xpc_copy_description(xpc_object_t object) {
    conn *c = xpc_get_type(object) == XPC_TYPE_CONNECTION ? attached(object, ATTACH_CONNECTION) : nullptr;
    if (c == nullptr) {
        return xpc_copy_description(object);
    }
    pthread_mutex_lock(&xpc_lock);
    char *description;
    asprintf(&description, "<connection: %p> { name = %s, listener = %s, pid = %d, euid = %d, egid = %d, asid = %d }",
             (void *)object, c->name != nullptr ? c->name : "(anonymous)", c->role == ROLE_LISTENER ? "true" : "false",
             c->has_remote ? c->remote.pid : 0, c->has_remote ? (int)c->remote.euid : -1,
             c->has_remote ? (int)c->remote.egid : -1, c->has_remote ? c->remote.asid : 0);
    pthread_mutex_unlock(&xpc_lock);
    return description;
}
DARWIN_SHIM(xpc_copy_description)
