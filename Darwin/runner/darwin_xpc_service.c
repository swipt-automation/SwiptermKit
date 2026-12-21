#include "darwin_xpc_service.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <uuid/uuid.h>

xpc_object_t darwin_xpc_plist(const char *path) {
    int fd = darwin_namespace_open(&darwin_runtime, path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return nullptr;
    }
    struct stat stat;
    xpc_object_t result = nullptr;
    if (fstat(fd, &stat) == 0 && S_ISREG(stat.st_mode) && stat.st_size > 0) {
        size_t size = (size_t)stat.st_size;
        void *bytes = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (bytes != MAP_FAILED) {
            result = xpc_create_from_plist(bytes, size);
            munmap(bytes, size);
            if (result && xpc_get_type(result) != XPC_TYPE_DICTIONARY) {
                xpc_release(result);
                result = nullptr;
            }
        }
    }
    close(fd);
    return result;
}

typedef enum {
    PROCESS,
    USER,
    SYSTEM,
} job_domain;

typedef struct {
    const char *name;
    uid_t uid;
    const unsigned char *instance;
    xpc_object_t request;
} job_search;

static void add_variable(xpc_object_t environment, const char *key, const char *value) {
    char *entry;
    asprintf(&entry, "%s=%s", key, value);
    xpc_array_set_string(environment, XPC_ARRAY_APPEND, entry);
    free(entry);
}

static bool build_job(job_search *search, const char *path, xpc_object_t info, job_domain domain) {
    bool bundle = domain == PROCESS;
    const char *label = xpc_dictionary_get_string(info, bundle ? "CFBundleIdentifier" : "Label");
    if (!label) {
        return false;
    }
    xpc_object_t options = info;
    const char *version = nullptr;
    char executable[DARWIN_PATH_MAX];
    const char *program;
    xpc_object_t arguments = nullptr;
    if (bundle) {
        const char *file = xpc_dictionary_get_string(info, "CFBundleExecutable");
        if (!file || strcmp(search->name, label)) {
            return false;
        }
        snprintf(executable, sizeof(executable), "%s/Contents/MacOS/%s", path, file);
        program = executable;
        options = xpc_dictionary_get_dictionary(info, "XPCService");
        const char *type = options ? xpc_dictionary_get_string(options, "ServiceType") : nullptr;
        if (type && !strcmp(type, "User")) {
            domain = USER;
            version = xpc_dictionary_get_string(info, "CFBundleVersion");
        } else if (type && !strcmp(type, "System")) {
            domain = SYSTEM;
        }
    } else {
        xpc_object_t names = xpc_dictionary_get_dictionary(info, "MachServices");
        if (!names || !xpc_dictionary_get_value(names, search->name) || xpc_dictionary_get_bool(info, "Disabled")) {
            return false;
        }
        arguments = xpc_dictionary_get_array(info, "ProgramArguments");
        program = xpc_dictionary_get_string(info, "Program");
        if (!program && arguments && xpc_array_get_count(arguments)) {
            program = xpc_array_get_string(arguments, 0);
        }
        if (!program) {
            return false;
        }
    }
    xpc_object_t request = search->request;
    uuid_string_t instance = {};
    if (search->instance) {
        uuid_unparse(search->instance, instance);
    }
    char *key;
    switch (domain) {
    case PROCESS:
        asprintf(&key, "pid/%llu/%s/%s", (unsigned long long)darwin_self->unique_id, instance, label);
        break;
    case USER:
        asprintf(&key, bundle ? "user/%u/%s/%s" : "agent/%u/%s/%s", search->uid, instance, label);
        break;
    case SYSTEM:
        asprintf(&key, bundle ? "system/%s/%s" : "daemon/%s/%s", instance, label);
        break;
    }
    xpc_dictionary_set_string(request, "key", key);
    xpc_dictionary_set_bool(request, "isolated", domain == PROCESS || search->instance);
    free(key);
    xpc_dictionary_set_string(request, "label", label);
    // A declared job owns its name even when its configured user cannot be resolved.
    uid_t uid = domain == SYSTEM ? 0 : search->uid;
    char username[256];
    const char *user = options ? xpc_dictionary_get_string(options, "UserName") : nullptr;
    if (user) {
        darwin_cred cred;
        if (!darwin_users_login(&darwin_runtime, user, &cred)) {
            return true;
        }
        uid = cred.uid;
    } else if (darwin_users_name(&darwin_runtime, uid, username, sizeof(username))) {
        user = username;
    } else {
        return true;
    }
    xpc_dictionary_set_string(request, "user", user);
    if (version) {
        xpc_dictionary_set_string(request, "version", version);
    }
    xpc_dictionary_set_string(request, "path", program);
    if (options) {
        static const char *const paths[] = {"WorkingDirectory", "StandardInPath", "StandardOutPath", "StandardErrorPath"};
        for (size_t i = 0; i < sizeof(paths) / sizeof(*paths); ++i) {
            const char *value = xpc_dictionary_get_string(options, paths[i]);
            if (value) {
                xpc_dictionary_set_string(request, paths[i], value);
            }
        }
    }
    if (arguments && xpc_array_get_count(arguments)) {
        xpc_dictionary_set_value(request, "argv", arguments);
    } else {
        xpc_object_t argv = xpc_array_create_empty();
        xpc_array_set_string(argv, XPC_ARRAY_APPEND, program);
        xpc_dictionary_set_value(request, "argv", argv);
        xpc_release(argv);
    }
    xpc_object_t variables = options ? xpc_dictionary_get_dictionary(options, "EnvironmentVariables") : nullptr;
    xpc_object_t environment = xpc_array_create_empty();
    if (variables) {
        xpc_dictionary_apply(variables, ^bool(const char *key, xpc_object_t value) {
            if (xpc_get_type(value) == XPC_TYPE_STRING && strcmp(key, "XPC_SERVICE_INSTANCE")) {
                add_variable(environment, key, xpc_string_get_string_ptr(value));
            }
            return true;
        });
    }
    add_variable(environment, "PATH", "/usr/bin:/bin:/usr/sbin:/sbin");
    add_variable(environment, "USER", user);
    add_variable(environment, "LOGNAME", user);
    char home[DARWIN_PATH_MAX], shell[DARWIN_PATH_MAX];
    if (darwin_users_home(&darwin_runtime, uid, home, shell)) {
        add_variable(environment, "HOME", home);
        add_variable(environment, "SHELL", shell);
    }
    add_variable(environment, "XPC_SERVICE_NAME", label);
    add_variable(environment, "XPC_FLAGS", "0x0");
    if (search->instance) {
        add_variable(environment, "XPC_SERVICE_INSTANCE", instance);
    }
    xpc_dictionary_set_value(request, "envp", environment);
    xpc_release(environment);
    return true;
}

static xpc_object_t pending_images;
static xpc_object_t bundle_services;

static void publish_service(const char *path, xpc_object_t info) {
    const char *label = xpc_dictionary_get_string(info, "CFBundleIdentifier");
    if (!label || !xpc_dictionary_get_string(info, "CFBundleExecutable") ||
        xpc_dictionary_get_value(bundle_services, label)) {
        return;
    }
    xpc_object_t service = xpc_dictionary_create_empty();
    xpc_dictionary_set_string(service, "path", path);
    xpc_dictionary_set_value(service, "info", info);
    xpc_dictionary_set_value(bundle_services, label, service);
    xpc_release(service);
}

static bool search_jobs(job_search *search, const char *directory, job_domain domain) {
    int fd = darwin_namespace_open(&darwin_runtime, directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    DIR *listing = fdopendir(fd);
    if (!listing) {
        close(fd);
        return false;
    }
    bool found = false;
    const char *suffix = domain == PROCESS ? ".xpc" : ".plist";
    size_t length = strlen(suffix);
    for (struct dirent *entry; !found && (entry = readdir(listing));) {
        if (entry->d_name[0] == '.' || entry->d_namlen <= length || strcmp(entry->d_name + entry->d_namlen - length, suffix)) {
            continue;
        }
        char path[DARWIN_PATH_MAX], plist[DARWIN_PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", directory, entry->d_name);
        snprintf(plist, sizeof(plist), "%s%s", path, domain == PROCESS ? "/Contents/Info.plist" : "");
        xpc_object_t info = darwin_xpc_plist(plist);
        if (info) {
            if (domain == PROCESS) {
                publish_service(path, info);
            } else {
                found = build_job(search, path, info, domain);
            }
            xpc_release(info);
        }
    }
    closedir(listing);
    return found;
}

static void add_image(const char *path) {
    char root[DARWIN_PATH_MAX];
    strlcpy(root, path, sizeof(root));
    char *file = strrchr(root, '/');
    *file++ = '\0';

    const char *metadata = "Info.plist";
    char *last = strrchr(root, '/');
    if (last) {
        *last = '\0';
        char *parent = strrchr(root, '/');
        if (parent && !strcmp(parent, "/Versions")) {
            // Loading another version still publishes services from the framework root.
            *parent = '\0';
            metadata = "Resources/Info.plist";
        } else if (!parent || strcmp(parent, "/Contents") || strcmp(last + 1, "MacOS")) {
            *last = '/';
        }
    }

    char plist[DARWIN_PATH_MAX];
    snprintf(plist, sizeof(plist), "%s/%s", root, metadata);
    xpc_object_t info = darwin_xpc_plist(plist);
    if (!info) {
        return;
    }
    const char *executable = xpc_dictionary_get_string(info, "CFBundleExecutable");
    bool matches = executable && !strcmp(file, executable);
    if (!executable) {
        const char *stem = strrchr(root, '/');
        stem = stem ? stem + 1 : root;
        const char *extension = strrchr(stem, '.');
        size_t length = extension ? (size_t)(extension - stem) : strlen(stem);
        matches = strlen(file) == length && !strncmp(file, stem, length);
    }
    xpc_release(info);
    if (matches) {
        char directory[DARWIN_PATH_MAX];
        snprintf(directory, sizeof(directory), "%s/XPCServices", root);
        search_jobs(nullptr, directory, PROCESS);
    }
}

// libxpc queues image paths until first use. Neither these paths nor the services
// already published to the process are withdrawn by dlclose.
void darwin_xpc_images_added(darwin_image *const *images, size_t count) {
    pthread_mutex_lock(&darwin_locks.bundles);
    for (size_t i = 0; i < count; ++i) {
        char path[DARWIN_PATH_MAX];
        if (!darwin_guest_path_from_host(&darwin_runtime, images[i]->host_path, path)) {
            continue;
        }
        if (bundle_services) {
            add_image(path);
        } else {
            if (!pending_images) {
                pending_images = xpc_array_create_empty();
            }
            xpc_array_set_string(pending_images, XPC_ARRAY_APPEND, path);
        }
    }
    pthread_mutex_unlock(&darwin_locks.bundles);
}

static void shim_xpc_init_services(void) {
    pthread_mutex_lock(&darwin_locks.bundles);
    if (!bundle_services) {
        bundle_services = xpc_dictionary_create_empty();
        if (pending_images) {
            add_image(xpc_array_get_string(pending_images, 0));
            for (size_t i = xpc_array_get_count(pending_images); i > 1; --i) {
                add_image(xpc_array_get_string(pending_images, i - 1));
            }
            xpc_release(pending_images);
            pending_images = nullptr;
        }
    }
    pthread_mutex_unlock(&darwin_locks.bundles);
}
DARWIN_SHIM(xpc_init_services)

static void shim_xpc_add_bundle(const char *path, int flags) {
    (void)flags;
    shim_xpc_init_services();
    pthread_mutex_lock(&darwin_locks.bundles);
    char directory[DARWIN_PATH_MAX];
    snprintf(directory, sizeof(directory), "%s/Contents/XPCServices", path);
    search_jobs(nullptr, directory, PROCESS);
    snprintf(directory, sizeof(directory), "%s/XPCServices", path);
    search_jobs(nullptr, directory, PROCESS);
    pthread_mutex_unlock(&darwin_locks.bundles);
}
DARWIN_SHIM(xpc_add_bundle)

static void find_job(job_search *search, darwin_xpc_scope scope) {
    if (scope == DARWIN_XPC_BOOTSTRAP || scope == DARWIN_XPC_BUNDLE) {
        shim_xpc_init_services();
        pthread_mutex_lock(&darwin_locks.bundles);
        xpc_object_t service = xpc_dictionary_get_dictionary(bundle_services, search->name);
        pthread_mutex_unlock(&darwin_locks.bundles);
        if (service) {
            build_job(search, xpc_dictionary_get_string(service, "path"),
                      xpc_dictionary_get_dictionary(service, "info"), PROCESS);
            return;
        }
        if (scope == DARWIN_XPC_BUNDLE) return;
    }
    if (scope != DARWIN_XPC_PRIVILEGED) {
        char home[DARWIN_PATH_MAX];
        if (darwin_users_home(&darwin_runtime, search->uid, home, nullptr)) {
            char agents[DARWIN_PATH_MAX];
            snprintf(agents, sizeof(agents), "%s/Library/LaunchAgents", home);
            if (search_jobs(search, agents, USER)) {
                return;
            }
        }
        if (search_jobs(search, "/Library/LaunchAgents", USER) ||
            search_jobs(search, "/System/Library/LaunchAgents", USER)) {
            return;
        }
    }
    if (!search_jobs(search, "/Library/LaunchDaemons", SYSTEM)) {
        search_jobs(search, "/System/Library/LaunchDaemons", SYSTEM);
    }
}

// A managed system job is supplied by a running guest service instead of a LaunchDaemons plist.
static xpc_object_t launch_job(const char *label, xpc_object_t plist) {
    xpc_connection_t broker = darwin_xpc_broker();
    xpc_connection_activate(broker);
    xpc_object_t request = xpc_dictionary_create_empty();
    xpc_dictionary_set_string(request, "job_label", label);
    if (plist) {
        xpc_dictionary_set_value(request, "definition", plist);
    }
    xpc_object_t reply = xpc_connection_send_message_with_reply_sync(broker, request);
    xpc_release(request);
    xpc_connection_cancel(broker);
    xpc_release(broker);
    int error = EIO;
    xpc_object_t result = nullptr;
    if (xpc_get_type(reply) == XPC_TYPE_DICTIONARY) {
        error = (int)xpc_dictionary_get_int64(reply, "errno");
        result = xpc_dictionary_get_dictionary(reply, "definition");
        if (result) {
            xpc_retain(result);
        }
    }
    xpc_release(reply);
    if (!result) {
        errno = error ?: ENOENT;
    }
    return result;
}

DARWIN_SHIM_AS(swipterm_launch_job, launch_job)

xpc_object_t darwin_xpc_job(const char *name, uid_t uid, darwin_xpc_scope scope, bool non_launching,
                            const unsigned char *instance) {
    xpc_object_t request = xpc_dictionary_create_empty();
    job_search search = {name, uid, instance, request};
    find_job(&search, scope);
    if (scope != DARWIN_XPC_BUNDLE && !xpc_dictionary_get_string(request, "key")) {
        xpc_dictionary_set_bool(request, "managed", true);
        if (instance) {
            xpc_dictionary_set_uuid(request, "instance", instance);
        }
    }
    if (scope == DARWIN_XPC_BUNDLE || scope == DARWIN_XPC_PRIVILEGED) {
        xpc_dictionary_set_bool(request, "isolated", true);
    }
    xpc_dictionary_set_string(request, "lookup", name);
    xpc_dictionary_set_bool(request, "non_launching", non_launching);
    return request;
}

xpc_connection_t darwin_xpc_broker(void) {
    xpc_connection_t broker = host_mach_service(darwin_runtime.registry->broker_name, nullptr, 0);
    xpc_connection_set_event_handler(broker, ^(xpc_object_t event) {
        (void)event;
    });
    return broker;
}

xpc_object_t darwin_xpc_lookup(xpc_connection_t broker, xpc_object_t request) {
    xpc_object_t reply = xpc_connection_send_message_with_reply_sync(broker, request);
    if (xpc_get_type(reply) == XPC_TYPE_DICTIONARY && !xpc_dictionary_get_value(reply, "endpoint") &&
        !xpc_dictionary_get_string(request, "key")) {
        // The broker only returns a definition for a registered job. Unresolved names cost one lookup.
        xpc_object_t definition = xpc_dictionary_get_dictionary(reply, "definition");
        job_search search = {xpc_dictionary_get_string(request, "lookup"), 0,
                             xpc_dictionary_get_uuid(request, "instance"), request};
        bool isolated = xpc_dictionary_get_bool(request, "isolated");
        bool found = definition && build_job(&search, nullptr, definition, SYSTEM);
        xpc_release(reply);
        if (!found) {
            return nullptr;
        }
        if (isolated) {
            xpc_dictionary_set_bool(request, "isolated", true);
        }
        reply = xpc_connection_send_message_with_reply_sync(broker, request);
    }
    return reply;
}

static char *shim_launch_version_for_user_service_4coresim(const char *name) {
    xpc_connection_t broker = darwin_xpc_broker();
    xpc_connection_activate(broker);
    xpc_object_t request = xpc_dictionary_create_empty();
    xpc_dictionary_set_string(request, "version", name);
    xpc_object_t reply = xpc_connection_send_message_with_reply_sync(broker, request);
    const char *version = xpc_get_type(reply) == XPC_TYPE_DICTIONARY
                              ? xpc_dictionary_get_string(reply, "version")
                              : nullptr;
    char *result = version ? strdup(version) : nullptr;
    xpc_release(reply);
    xpc_release(request);
    xpc_connection_cancel(broker);
    xpc_release(broker);
    // xpc_init_services publishes user services before their first request starts a process.
    if (!result) {
        pthread_mutex_lock(&darwin_locks.bundles);
        xpc_object_t service = bundle_services ? xpc_dictionary_get_dictionary(bundle_services, name) : nullptr;
        xpc_object_t info = service ? xpc_dictionary_get_dictionary(service, "info") : nullptr;
        xpc_object_t options = info ? xpc_dictionary_get_dictionary(info, "XPCService") : nullptr;
        const char *type = options ? xpc_dictionary_get_string(options, "ServiceType") : nullptr;
        if (type && !strcmp(type, "User")) {
            const char *declared = xpc_dictionary_get_string(info, "CFBundleVersion");
            result = declared ? strdup(declared) : nullptr;
        }
        pthread_mutex_unlock(&darwin_locks.bundles);
    }
    return result;
}
DARWIN_SHIM(launch_version_for_user_service_4coresim)

// MARK: - Bootstrap service lookup

extern mach_port_t xpc_endpoint_copy_listener_port_4sim(xpc_endpoint_t);
extern kern_return_t bootstrap_look_up(mach_port_t, const char *, mach_port_t *);
extern kern_return_t bootstrap_look_up2(mach_port_t, const char *, mach_port_t *, pid_t, uint64_t);
extern kern_return_t bootstrap_look_up3(mach_port_t, const char *, mach_port_t *, pid_t, const uuid_t, uint64_t);
extern kern_return_t bootstrap_look_up_per_user(mach_port_t, const char *, uid_t, mach_port_t *);

enum {
    BOOTSTRAP_UNKNOWN_SERVICE = 1102,
    BOOTSTRAP_PER_PID_SERVICE = 1 << 0,
    BOOTSTRAP_PRIVILEGED_SERVER = 1 << 3,
    BOOTSTRAP_SPECIFIC_INSTANCE = 1 << 5,
};

static bool guest_service(const char *name, mach_port_t *port, uid_t uid, pid_t pid, const uuid_t instance,
                          uint64_t flags) {
    if ((flags & BOOTSTRAP_PER_PID_SERVICE) && pid != getpid()) {
        return false;
    }
    darwin_xpc_scope scope = flags & BOOTSTRAP_PRIVILEGED_SERVER ? DARWIN_XPC_PRIVILEGED : DARWIN_XPC_BOOTSTRAP;
    xpc_object_t request = darwin_xpc_job(name, uid, scope, false,
                                          flags & BOOTSTRAP_SPECIFIC_INSTANCE ? instance : nullptr);
    xpc_connection_t broker = darwin_xpc_broker();
    xpc_connection_activate(broker);
    xpc_object_t reply = darwin_xpc_lookup(broker, request);
    xpc_release(request);
    xpc_connection_cancel(broker);
    xpc_release(broker);
    if (!reply) {
        return false;
    }
    xpc_object_t endpoint = xpc_get_type(reply) == XPC_TYPE_DICTIONARY
                                ? xpc_dictionary_get_value(reply, "endpoint")
                                : nullptr;
    *port = endpoint ? xpc_endpoint_copy_listener_port_4sim(endpoint) : MACH_PORT_NULL;
    xpc_release(reply);
    return true;
}

static kern_return_t shim_bootstrap_look_up(mach_port_t bp, const char *name, mach_port_t *port) {
    if (guest_service(name, port, darwin_cred_current()->uid, 0, nullptr, 0)) {
        return MACH_PORT_VALID(*port) ? KERN_SUCCESS : BOOTSTRAP_UNKNOWN_SERVICE;
    }
    return bootstrap_look_up(bp, name, port);
}
DARWIN_SHIM(bootstrap_look_up)

static kern_return_t shim_bootstrap_look_up2(mach_port_t bp, const char *name, mach_port_t *port, pid_t pid,
                                             uint64_t flags) {
    if (guest_service(name, port, darwin_cred_current()->uid, pid, nullptr, flags)) {
        return MACH_PORT_VALID(*port) ? KERN_SUCCESS : BOOTSTRAP_UNKNOWN_SERVICE;
    }
    return bootstrap_look_up2(bp, name, port, pid, flags);
}
DARWIN_SHIM(bootstrap_look_up2)

static kern_return_t shim_bootstrap_look_up3(mach_port_t bp, const char *name, mach_port_t *port, pid_t pid,
                                             const uuid_t instance, uint64_t flags) {
    if (guest_service(name, port, darwin_cred_current()->uid, pid, instance, flags)) {
        return MACH_PORT_VALID(*port) ? KERN_SUCCESS : BOOTSTRAP_UNKNOWN_SERVICE;
    }
    return bootstrap_look_up3(bp, name, port, pid, instance, flags);
}
DARWIN_SHIM(bootstrap_look_up3)

static kern_return_t shim_bootstrap_look_up_per_user(mach_port_t bp, const char *name, uid_t uid, mach_port_t *port) {
    if (name && guest_service(name, port, uid, 0, nullptr, 0)) {
        return MACH_PORT_VALID(*port) ? KERN_SUCCESS : BOOTSTRAP_UNKNOWN_SERVICE;
    }
    return bootstrap_look_up_per_user(bp, name, uid, port);
}
DARWIN_SHIM(bootstrap_look_up_per_user)
