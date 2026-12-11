#include "corefoundation.h"

#include <pthread.h>
#include <pwd.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// MARK: - Paths

const char *host_cpath(const char *path, bool follow, char host[PATH_MAX]) {
    if (path == nullptr || path[0] == '\0') {
        return path;
    }
    return swipterm_path_to_host(path, host, follow) ? host : path;
}

static bool c_string(CFStringRef string, char buffer[PATH_MAX]) {
    return string != nullptr && CFStringGetFileSystemRepresentation(string, buffer, PATH_MAX);
}

CFStringRef host_string(CFStringRef path, bool follow) {
    char guest[PATH_MAX], host[PATH_MAX];
    if (!c_string(path, guest) || guest[0] == '\0' || !swipterm_path_to_host(guest, host, follow) ||
        strcmp(guest, host) == 0) {
        return path == nullptr ? nullptr : CFRetain(path);
    }
    return CFStringCreateWithFileSystemRepresentation(nullptr, host);
}

CFStringRef guest_string(CFStringRef host) {
    char path[PATH_MAX], guest[PATH_MAX];
    if (!c_string(host, path) || path[0] != '/') {
        return host == nullptr ? nullptr : CFRetain(host);
    }
    swipterm_path_to_guest(path, guest);
    if (strcmp(path, guest) == 0) {
        return CFRetain(host);
    }
    return CFStringCreateWithFileSystemRepresentation(nullptr, guest);
}

CFURLRef host_url(const char *path, bool directory) {
    char host[PATH_MAX];
    const char *translated = host_cpath(path, true, host);
    return HOST(CFURLCreateFromFileSystemRepresentation)(nullptr, (const UInt8 *)translated,
                                                          (CFIndex)strlen(translated), directory);
}

bool in_container(const char *host) {
    char guest[PATH_MAX];
    swipterm_path_to_guest(host, guest);
    return strcmp(guest, host) != 0;
}

// MARK: - Process objects

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

void objects_lock(void) {
    pthread_mutex_lock(&lock);
}

void objects_unlock(void) {
    pthread_mutex_unlock(&lock);
}

CFTypeRef process_object(CFStringRef key, CFTypeRef (*create)(void)) {
    CFTypeRef object = swipterm_process_object(key, nullptr);
    if (object == nullptr) {
        CFTypeRef candidate = create();
        object = swipterm_process_object(key, candidate);
        if (candidate != nullptr) {
            CFRelease(candidate);
        }
    }
    return object;
}

// MARK: - Users

void guest_home(char home[PATH_MAX]) {
    const char *fixed = getenv("CFFIXED_USER_HOME");
    struct passwd *entry = getpwuid(geteuid());
    const char *variable = getenv("HOME");
    if (fixed != nullptr && fixed[0] == '/') {
        strlcpy(home, fixed, PATH_MAX);
    } else if (entry != nullptr && entry->pw_dir != nullptr) {
        strlcpy(home, entry->pw_dir, PATH_MAX);
    } else {
        strlcpy(home, variable != nullptr ? variable : "/var/root", PATH_MAX);
    }
}

bool user_home(const char *name, char home[PATH_MAX]) {
    struct passwd *current = getpwuid(geteuid());
    if (name == nullptr || (current != nullptr && current->pw_name != nullptr && strcmp(name, current->pw_name) == 0)) {
        guest_home(home);
        return true;
    }
    struct passwd *entry = getpwnam(name);
    return entry != nullptr && entry->pw_dir != nullptr && strlcpy(home, entry->pw_dir, PATH_MAX) < PATH_MAX;
}

EXPORT CFURLRef CFCopyHomeDirectoryURL(void) {
    char home[PATH_MAX];
    guest_home(home);
    return host_url(home, true);
}

EXPORT CFURLRef CFCopyHomeDirectoryURLForUser(CFStringRef name) {
    char user[256], home[PATH_MAX];
    if (name != nullptr && !CFStringGetCString(name, user, sizeof(user), kCFStringEncodingUTF8)) {
        return nullptr;
    }
    return user_home(name == nullptr ? nullptr : user, home) ? host_url(home, true) : nullptr;
}
