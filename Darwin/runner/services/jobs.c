#include "runner/services/jobs.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/filesystem.h"
#include "runner/process/entitlements.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "runner/system/ports.h"
#include "shared/allocation.h"
#include "shared/credentials.h"
#include "shared/namespace.h"
#include "shared/plist.h"
#include "shared/ports.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <uuid/uuid.h>
#ifdef DARWIN_WORKER
#include "worker/control.h"
#include "worker/shim.h"

#include <mach/mach.h>
#include <pthread.h>

extern xpc_endpoint_t xpc_endpoint_create_mach_port_4sim(mach_port_t);
#endif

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

static xpc_object_t read_plist(const char *path) {
    DARWIN_NODE(node);
    return darwin_namespace_resolve(&darwin_runtime, path, true, &node) ? darwin_plist_load(&node) : nullptr;
}

static void publish_services(const char *directory) {
    DIR *listing = shim_opendir(directory);
    if (!listing) {
        return;
    }
    const char *suffix = ".xpc";
    size_t length = strlen(suffix);
    for (struct dirent *entry; (entry = shim_readdir(listing));) {
        if (entry->d_name[0] == '.' || entry->d_namlen <= length ||
            strcmp(entry->d_name + entry->d_namlen - length, suffix)) {
            continue;
        }
        char path[DARWIN_PATH_MAX], plist[DARWIN_PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", directory, entry->d_name);
        snprintf(plist, sizeof(plist), "%s/Contents/Info.plist", path);
        xpc_object_t info = read_plist(plist);
        if (info) {
            publish_service(path, info);
            xpc_release(info);
        }
    }
    darwin_closedir(listing);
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
    xpc_object_t info = read_plist(plist);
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
        publish_services(directory);
    }
}

// libxpc queues image paths until first use. Neither these paths nor the services
// already published to the process are withdrawn by dlclose.
void darwin_xpc_images_added(darwin_image *const *images, size_t count) {
    pthread_mutex_lock(&darwin_locks.bundles);
    for (size_t i = 0; i < count; ++i) {
        const char *path = images[i]->real_path;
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
    publish_services(directory);
    snprintf(directory, sizeof(directory), "%s/XPCServices", path);
    publish_services(directory);
    pthread_mutex_unlock(&darwin_locks.bundles);
}
DARWIN_SHIM(xpc_add_bundle)

static xpc_object_t bundled_service(const char *name) {
    shim_xpc_init_services();
    pthread_mutex_lock(&darwin_locks.bundles);
    xpc_object_t service = xpc_dictionary_get_dictionary(bundle_services, name);
    pthread_mutex_unlock(&darwin_locks.bundles);
    return service;
}

// Describes the process of a bundled service like a job. Returns whether it belongs to this process alone.
static bool describe_service(xpc_object_t request, xpc_object_t service, uid_t uid, const unsigned char *instance) {
    xpc_object_t info = xpc_dictionary_get_dictionary(service, "info");
    const char *label = xpc_dictionary_get_string(info, "CFBundleIdentifier");
    xpc_object_t options = xpc_dictionary_get_dictionary(info, "XPCService");
    const char *type = options ? xpc_dictionary_get_string(options, "ServiceType") : nullptr;
    bool user = type && !strcmp(type, "User");
    bool system = type && !strcmp(type, "System");
    uuid_string_t suffix = {};
    if (instance) {
        uuid_unparse(instance, suffix);
    }
    char *key;
    if (user) {
        runtime_asprintf(&key, "user/%u/%s/%s", uid, suffix, label);
    } else if (system) {
        runtime_asprintf(&key, "system/%s/%s", suffix, label);
    } else {
        runtime_asprintf(&key, "pid/%llu/%s/%s", (unsigned long long)darwin_self->unique_id, suffix, label);
    }
    char program[DARWIN_PATH_MAX];
    snprintf(program, sizeof(program), "%s/Contents/MacOS/%s", xpc_dictionary_get_string(service, "path"),
             xpc_dictionary_get_string(info, "CFBundleExecutable"));
    xpc_object_t definition = options ? xpc_copy(options) : xpc_dictionary_create_empty();
    xpc_dictionary_set_string(definition, "Program", program);
    xpc_object_t description = xpc_dictionary_create_empty();
    xpc_dictionary_set_string(description, "key", key);
    xpc_dictionary_set_string(description, "label", label);
    xpc_dictionary_set_int64(description, "uid", system ? -1 : (int64_t)uid);
    xpc_dictionary_set_value(description, "definition", definition);
    const char *version = user ? xpc_dictionary_get_string(info, "CFBundleVersion") : nullptr;
    if (version) {
        xpc_dictionary_set_string(description, "version", version);
    }
    xpc_dictionary_set_value(request, "service", description);
    xpc_release(description);
    xpc_release(definition);
    runtime_free(key);
    return !user && !system;
}

// MARK: - Broker

void darwin_xpc_reset(void) {
    pthread_mutex_lock(&darwin_locks.bundles);
    if (pending_images) {
        xpc_release(pending_images);
        pending_images = nullptr;
    }
    if (bundle_services) {
        xpc_release(bundle_services);
        bundle_services = nullptr;
    }
    pthread_mutex_unlock(&darwin_locks.bundles);
}

#ifdef DARWIN_WORKER
static xpc_endpoint_t broker_endpoint;
static pthread_once_t broker_endpoint_once = PTHREAD_ONCE_INIT;

static void init_broker_endpoint(void) {
    if (MACH_PORT_VALID(worker_xpc_broker_port)) {
        // Consumes the send right.
        broker_endpoint = xpc_endpoint_create_mach_port_4sim(worker_xpc_broker_port);
    }
}
#endif

bool darwin_xpc_has_broker(void) {
#ifdef DARWIN_WORKER
    return MACH_PORT_VALID(worker_xpc_broker_port);
#else
    return *darwin_runtime.registry->broker_name != '\0';
#endif
}

xpc_connection_t darwin_xpc_broker(void) {
#ifdef DARWIN_WORKER
    worker_taint();
    pthread_once(&broker_endpoint_once, init_broker_endpoint);
    xpc_connection_t broker =
        broker_endpoint ? xpc_connection_create_from_endpoint(broker_endpoint) : host_mach_service("", nullptr, 0);
#else
    xpc_connection_t broker = host_mach_service(darwin_runtime.registry->broker_name, nullptr, 0);
#endif
    xpc_connection_set_event_handler(broker, ^(xpc_object_t event) { (void)event; });
    return broker;
}

void darwin_xpc_close(xpc_connection_t connection) {
    if (connection != nullptr) {
        xpc_connection_cancel(connection);
        xpc_release(connection);
    }
}

static xpc_object_t broker_request(xpc_object_t request) {
    xpc_connection_t broker = darwin_xpc_broker();
    xpc_connection_activate(broker);
    xpc_object_t reply = xpc_connection_send_message_with_reply_sync(broker, request);
    darwin_xpc_close(broker);
    xpc_release(request);
    return reply;
}

xpc_object_t darwin_launchd_request(xpc_object_t request) {
    xpc_object_t entitlements = darwin_entitlements(0);
    xpc_dictionary_set_value(
        request, "manager",
        entitlements ? xpc_dictionary_get_value(entitlements, "com.apple.private.xpc.launchd.job-manager") : nullptr);
    if (entitlements) {
        xpc_release(entitlements);
    }
    xpc_object_t reply = broker_request(xpc_retain(request));
    int error = xpc_get_type(reply) == XPC_TYPE_DICTIONARY ? (int)xpc_dictionary_get_int64(reply, "error") : EIO;
    if (error) {
        xpc_release(reply);
        errno = error;
        return nullptr;
    }
    return reply;
}
DARWIN_SHIM_AS(swipterm_launchd_request, darwin_launchd_request)

int darwin_launch_socket(int fd) {
    fd = darwin_fd_imported(fd);
    if (fd >= 0 && darwin_port_socket_proto(fd) == DARWIN_PORT_UDP) {
        int reuse = 0;
        socklen_t size = sizeof(reuse);
        getsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &reuse, &size);
        darwin_udp_mark(fd, reuse ? DARWIN_UDP_NATIVE : DARWIN_UDP_SOCKET);
    }
    return fd;
}

static int shim_launch_activate_socket(const char *name, int **descriptors, size_t *count) {
    *descriptors = nullptr;
    *count = 0;
    xpc_object_t request = xpc_dictionary_create_empty();
    xpc_dictionary_set_string(request, "launchd", "activate");
    xpc_dictionary_set_string(request, "socket", name);
    xpc_object_t reply = darwin_launchd_request(request);
    xpc_release(request);
    if (!reply) {
        return errno;
    }
    xpc_object_t sockets = xpc_dictionary_get_array(reply, "descriptors");
    size_t available = xpc_array_get_count(sockets);
    *descriptors = guest_calloc(available, sizeof(**descriptors));
    for (size_t i = 0; i < available; ++i) {
        int fd = darwin_launch_socket(xpc_array_dup_fd(sockets, i));
        if (fd >= 0) {
            (*descriptors)[(*count)++] = fd;
        }
    }
    xpc_release(reply);
    if (*count > 0) {
        darwin_ports_start();
    }
    return 0;
}
DARWIN_SHIM(launch_activate_socket)

xpc_object_t darwin_xpc_job(const char *name, uid_t uid, darwin_xpc_scope scope, bool non_launching,
                            const unsigned char *instance) {
    xpc_object_t request = xpc_dictionary_create_empty();
    xpc_object_t service =
        scope == DARWIN_XPC_BOOTSTRAP || scope == DARWIN_XPC_BUNDLE ? bundled_service(name) : nullptr;
    bool isolated = service ? describe_service(request, service, uid, instance)
                            : scope == DARWIN_XPC_BUNDLE || scope == DARWIN_XPC_PRIVILEGED;
    xpc_dictionary_set_string(request, "lookup", name);
    xpc_dictionary_set_int64(request, "uid", uid);
    xpc_dictionary_set_bool(request, "bundle", scope == DARWIN_XPC_BUNDLE);
    xpc_dictionary_set_bool(request, "privileged", scope == DARWIN_XPC_PRIVILEGED);
    xpc_dictionary_set_bool(request, "isolated", isolated || instance);
    xpc_dictionary_set_bool(request, "non_launching", non_launching);
    if (instance) {
        xpc_dictionary_set_uuid(request, "instance", instance);
    }
    return request;
}

xpc_object_t darwin_xpc_lookup(xpc_connection_t broker, xpc_object_t request) {
    xpc_object_t reply = xpc_connection_send_message_with_reply_sync(broker, request);
    if (xpc_get_type(reply) == XPC_TYPE_DICTIONARY && !xpc_dictionary_get_value(reply, "endpoint") &&
        !xpc_dictionary_get_bool(reply, "declared")) {
        xpc_release(reply);
        return nullptr;
    }
    return reply;
}

static char *shim_launch_version_for_user_service_4coresim(const char *name) {
    xpc_object_t request = xpc_dictionary_create_empty();
    xpc_dictionary_set_string(request, "version", name);
    xpc_object_t reply = broker_request(request);
    const char *version =
        xpc_get_type(reply) == XPC_TYPE_DICTIONARY ? xpc_dictionary_get_string(reply, "version") : nullptr;
    char *result = version ? guest_strdup(version) : nullptr;
    xpc_release(reply);
    // xpc_init_services publishes user services before their first request starts a process.
    if (!result) {
        xpc_object_t declared = nullptr;
        pthread_mutex_lock(&darwin_locks.bundles);
        xpc_object_t service = bundle_services ? xpc_dictionary_get_dictionary(bundle_services, name) : nullptr;
        xpc_object_t info = service ? xpc_dictionary_get_dictionary(service, "info") : nullptr;
        xpc_object_t options = info ? xpc_dictionary_get_dictionary(info, "XPCService") : nullptr;
        const char *type = options ? xpc_dictionary_get_string(options, "ServiceType") : nullptr;
        if (type && !strcmp(type, "User")) {
            declared = xpc_dictionary_get_value(info, "CFBundleVersion");
            if (declared) {
                xpc_retain(declared);
            }
        }
        pthread_mutex_unlock(&darwin_locks.bundles);
        if (declared) {
            const char *text = xpc_string_get_string_ptr(declared);
            result = text ? guest_strdup(text) : nullptr;
            xpc_release(declared);
        }
    }
    return result;
}
DARWIN_SHIM(launch_version_for_user_service_4coresim)

static int shim_launch_bootout_user_service_4coresim(const char *name) {
    xpc_object_t request = xpc_dictionary_create_empty();
    xpc_dictionary_set_string(request, "launchd", "bootout");
    xpc_dictionary_set_int64(request, "domain", darwin_cred_current()->uid);
    xpc_dictionary_set_string(request, "label", name);
    xpc_dictionary_set_bool(request, "user-service", true);
    xpc_object_t reply = darwin_launchd_request(request);
    xpc_release(request);
    if (!reply) {
        return errno;
    }
    xpc_release(reply);
    return 0;
}
DARWIN_SHIM(launch_bootout_user_service_4coresim)
