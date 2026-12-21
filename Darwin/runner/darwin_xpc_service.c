#include "darwin_xpc_service.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <uuid/uuid.h>

extern xpc_connection_t host_mach_service(const char *, dispatch_queue_t, uint64_t)
    __asm__("_xpc_connection_create_mach_service");

static char **bundles;
static size_t bundle_count;
static pthread_once_t bundle_once = PTHREAD_ONCE_INIT;

static void bundles_init(void) {
    const char *path = darwin_guest.path;
    const char *executable = strrchr(path, '/');
    static const char marker[] = "/Contents/MacOS";
    if (executable && executable - path > (ptrdiff_t)sizeof(marker) - 1 &&
        !strncmp(executable - sizeof(marker) + 1, marker, sizeof(marker) - 1)) {
        bundles = malloc(sizeof(char *));
        bundles[bundle_count++] = strndup(path, (size_t)(executable - path) - sizeof(marker) + 1);
    }
}

static void shim_xpc_init_services(void) {
    pthread_once(&bundle_once, bundles_init);
}
DARWIN_SHIM(xpc_init_services)

static void shim_xpc_add_bundle(const char *path, int flags) {
    (void)flags;
    shim_xpc_init_services();
    pthread_mutex_lock(&darwin_locks.bundles);
    bundles = realloc(bundles, (bundle_count + 1) * sizeof(char *));
    bundles[bundle_count++] = strdup(path);
    pthread_mutex_unlock(&darwin_locks.bundles);
}
DARWIN_SHIM(xpc_add_bundle)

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
    uid_t uid = domain == SYSTEM ? 0 : search->uid;
    char username[256];
    const char *user = options ? xpc_dictionary_get_string(options, "UserName") : nullptr;
    if (user) {
        darwin_cred cred;
        if (!darwin_users_login(&darwin_runtime, user, &cred)) {
            return false;
        }
        uid = cred.uid;
    } else if (darwin_users_name(&darwin_runtime, uid, username, sizeof(username))) {
        user = username;
    } else {
        return false;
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
        asprintf(&key, "user/%u/%s/%s", search->uid, instance, label);
        break;
    case SYSTEM:
        asprintf(&key, "system/%s/%s", instance, label);
        break;
    }
    xpc_dictionary_set_string(request, "key", key);
    xpc_dictionary_set_bool(request, "isolated", domain == PROCESS || search->instance);
    free(key);
    xpc_dictionary_set_string(request, "label", label);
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
            found = build_job(search, path, info, domain);
            xpc_release(info);
        }
    }
    closedir(listing);
    return found;
}

static bool find_job(job_search *search, bool bundle, bool privileged) {
    if (!privileged) {
        shim_xpc_init_services();
        pthread_mutex_lock(&darwin_locks.bundles);
        bool found = false;
        for (size_t i = bundle_count; !found && i > 0; --i) {
            char directory[DARWIN_PATH_MAX];
            snprintf(directory, sizeof(directory), "%s/Contents/XPCServices", bundles[i - 1]);
            found = search_jobs(search, directory, PROCESS);
            if (!found) {
                snprintf(directory, sizeof(directory), "%s/XPCServices", bundles[i - 1]);
                found = search_jobs(search, directory, PROCESS);
            }
        }
        pthread_mutex_unlock(&darwin_locks.bundles);
        if (found || bundle) {
            return found;
        }
        char home[DARWIN_PATH_MAX];
        if (darwin_users_home(&darwin_runtime, search->uid, home, nullptr)) {
            char agents[DARWIN_PATH_MAX];
            snprintf(agents, sizeof(agents), "%s/Library/LaunchAgents", home);
            if (search_jobs(search, agents, USER)) {
                return true;
            }
        }
        if (search_jobs(search, "/Library/LaunchAgents", USER) ||
            search_jobs(search, "/System/Library/LaunchAgents", USER)) {
            return true;
        }
    }
    return search_jobs(search, "/Library/LaunchDaemons", SYSTEM) ||
           search_jobs(search, "/System/Library/LaunchDaemons", SYSTEM);
}

xpc_object_t darwin_xpc_job(const char *name, uid_t uid, bool bundle, bool privileged, bool non_launching,
                            const unsigned char *instance) {
    xpc_object_t request = xpc_dictionary_create_empty();
    job_search search = {name, uid, instance, request};
    if (!find_job(&search, bundle, privileged) && bundle) {
        xpc_release(request);
        return nullptr;
    }
    xpc_dictionary_set_string(request, "lookup", name);
    xpc_dictionary_set_bool(request, "non_launching", non_launching);
    return request;
}

xpc_connection_t darwin_xpc_broker(void) {
    return host_mach_service(darwin_runtime.registry->broker_name, nullptr, 0);
}

static char *shim_launch_version_for_user_service_4coresim(const char *name) {
    xpc_connection_t broker = darwin_xpc_broker();
    xpc_connection_set_event_handler(broker, ^(xpc_object_t event) {
        (void)event;
    });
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
    return result;
}
DARWIN_SHIM(launch_version_for_user_service_4coresim)
