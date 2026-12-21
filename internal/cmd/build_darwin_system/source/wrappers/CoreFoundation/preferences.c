// Preferences of the container live in property lists under its Library/Preferences directories, as cfprefsd keeps
// them on macOS. Every change goes to the file at once, so that every process reads what the others wrote.
#include "corefoundation.h"
#include "preference_paths.h"

#include <crt_externs.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/file.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define GLOBAL_DOMAIN ".GlobalPreferences"

// MARK: - Files

// The domain that `application` names.
static CFStringRef domain_name(CFStringRef application) {
    if (application == nullptr || CFEqual(application, kCFPreferencesCurrentApplication)) {
        return current_application();
    }
    if (CFEqual(application, kCFPreferencesAnyApplication) || CFEqual(application, CFSTR("NSGlobalDomain"))) {
        return CFSTR(GLOBAL_DOMAIN);
    }
    return CFRetain(application);
}

static bool any_user(CFStringRef user) {
    return user != nullptr && CFEqual(user, kCFPreferencesAnyUser);
}

static bool current_host(CFStringRef host) {
    return host != nullptr && CFEqual(host, kCFPreferencesCurrentHost);
}

// A search may visit several domains and both host scopes. Resolve its user's home only once.
typedef struct {
    char home[PATH_MAX];
} preference_search;

static bool domain_file(preference_search *search, CFStringRef domain, bool all_users, bool by_host, char path[PATH_MAX]) {
    char name[PATH_MAX];
    if (!CFStringGetFileSystemRepresentation(domain, name, sizeof(name))) {
        return false;
    }
    size_t length = strlen(name);
    bool plist = length > 6 && strcmp(name + length - 6, ".plist") == 0;
    if (name[0] == '/') {
        return snprintf(path, PATH_MAX, "%s%s", name, plist ? "" : ".plist") < PATH_MAX;
    }
    if (!all_users && search->home[0] == '\0') {
        guest_home(search->home);
    }
    return preference_path(all_users ? "" : search->home, name, by_host, path);
}

static CFMutableDictionaryRef empty_values(void) {
    return CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
}

static pthread_mutex_t preferences_lock = PTHREAD_MUTEX_INITIALIZER;
static CFMutableDictionaryRef suites;

// Record the version of the file we opened: another process can replace the path during a read.
static CFDictionaryRef file_read(const char *path, struct stat *version) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0 || fstat(fd, version) != 0 || version->st_size <= 0) {
        if (fd >= 0) {
            close(fd);
        }
        return nullptr;
    }
    CFMutableDataRef data = CFDataCreateMutable(nullptr, 0);
    CFDataSetLength(data, (CFIndex)version->st_size);
    ssize_t total = 0;
    while (total < version->st_size) {
        ssize_t count = read(fd, CFDataGetMutableBytePtr(data) + total, (size_t)(version->st_size - total));
        if (count <= 0) {
            break;
        }
        total += count;
    }
    close(fd);
    CFDataSetLength(data, (CFIndex)total);
    CFPropertyListRef values =
        CFPropertyListCreateWithData(nullptr, data, kCFPropertyListImmutable, nullptr, nullptr);
    CFRelease(data);
    if (values != nullptr && CFGetTypeID(values) == CFDictionaryGetTypeID()) {
        return values;
    }
    if (values != nullptr) {
        CFRelease(values);
    }
    return nullptr;
}

static void make_directories(char *path) {
    for (char *slash = strchr(path + 1, '/'); slash != nullptr; slash = strchr(slash + 1, '/')) {
        *slash = '\0';
        mkdir(path, 0755);
        *slash = '/';
    }
}

// Replaces the file with `values`, removing it when there are none.
static bool file_write(const char *path, CFDictionaryRef values) {
    if (CFDictionaryGetCount(values) == 0) {
        return unlink(path) == 0 || errno == ENOENT;
    }
    CFDataRef data = CFPropertyListCreateData(nullptr, values, kCFPropertyListBinaryFormat_v1_0, 0, nullptr);
    if (data == nullptr) {
        return false;
    }
    char temporary[PATH_MAX];
    snprintf(temporary, sizeof(temporary), "%s.XXXXXX", path);
    int fd = mkstemp(temporary);
    bool written = fd >= 0 && write(fd, CFDataGetBytePtr(data), (size_t)CFDataGetLength(data)) == CFDataGetLength(data);
    if (fd >= 0) {
        fchmod(fd, 0600);
        written = close(fd) == 0 && written;
    }
    CFRelease(data);
    if (written && rename(temporary, path) == 0) {
        return true;
    }
    if (fd >= 0) {
        unlink(temporary);
    }
    return false;
}

static void value_set(CFMutableDictionaryRef values, CFStringRef key, CFPropertyListRef value) {
    if (value == nullptr) {
        CFDictionaryRemoveValue(values, key);
        return;
    }
    CFPropertyListRef copy = CFPropertyListCreateDeepCopy(nullptr, value, kCFPropertyListMutableContainers);
    CFDictionarySetValue(values, key, copy);
    CFRelease(copy);
}

// Sets the values of `set` and removes the keys `removed` in the file of a domain. Processes take turns at it by
// locking the directory of the file.
static bool domain_change(CFStringRef application, CFStringRef user, CFStringRef host, CFDictionaryRef set,
                          CFArrayRef removed) {
    CFStringRef domain = domain_name(application);
    char path[PATH_MAX];
    bool found = domain_file(&(preference_search){}, domain, any_user(user), current_host(host), path);
    CFRelease(domain);
    if (!found) {
        return false;
    }
    char directory[PATH_MAX];
    strlcpy(directory, path, sizeof(directory));
    make_directories(directory);
    *strrchr(directory, '/') = '\0';
    int lock = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (lock < 0 || flock(lock, LOCK_EX) != 0) {
        if (lock >= 0) {
            close(lock);
        }
        return false;
    }
    struct stat version;
    CFDictionaryRef previous = file_read(path, &version);
    CFMutableDictionaryRef values =
        previous == nullptr ? empty_values() : CFDictionaryCreateMutableCopy(nullptr, 0, previous);
    if (previous != nullptr) {
        CFRelease(previous);
    }
    if (set != nullptr) {
        CFIndex count = CFDictionaryGetCount(set);
        const void **keys = malloc(sizeof(void *) * (size_t)count * 2);
        const void **objects = keys + count;
        CFDictionaryGetKeysAndValues(set, keys, objects);
        for (CFIndex index = 0; index < count; ++index) {
            value_set(values, keys[index], objects[index]);
        }
        free(keys);
    }
    for (CFIndex index = 0; removed != nullptr && index < CFArrayGetCount(removed); ++index) {
        CFDictionaryRemoveValue(values, CFArrayGetValueAtIndex(removed, index));
    }
    bool written = file_write(path, values);
    close(lock);
    CFRelease(values);
    return written;
}

typedef struct {
    dev_t device;
    uint32_t generation;
    ino_t inode;
    off_t size;
    struct timespec modified;
    struct timespec changed;
} file_version;

static file_version version_of(const struct stat *info) {
    return (file_version){info->st_dev, info->st_gen, info->st_ino, info->st_size, info->st_mtimespec, info->st_ctimespec};
}

// Reuse the immutable plist for this process while its file is unchanged. Check the guest path on every
// lookup, including misses, so direct edits and changes by other processes are visible immediately.
static CFDictionaryRef domain_values(preference_search *search, CFStringRef domain, bool all_users, bool by_host) {
    char path[PATH_MAX];
    struct stat info;
    if (!domain_file(search, domain, all_users, by_host, path) || stat(path, &info) != 0 || info.st_size <= 0) {
        return empty_values();
    }
    // Leave permission checks that can depend on group membership to open().
    bool readable = (info.st_mode & 0444) == 0444 || (info.st_uid == geteuid() && (info.st_mode & S_IRUSR) != 0);
    if (!S_ISREG(info.st_mode) || !readable) {
        return file_read(path, &info) ?: empty_values();
    }
    static CFMutableDictionaryRef files;
    CFStringRef name = CFStringCreateWithFileSystemRepresentation(nullptr, path);
    file_version version = version_of(&info);
    pthread_mutex_lock(&preferences_lock);
    if (files == nullptr) {
        files = empty_values();
    }
    CFArrayRef entry = CFDictionaryGetValue(files, name);
    if (entry != nullptr && memcmp(CFDataGetBytePtr(CFArrayGetValueAtIndex(entry, 0)), &version, sizeof(version)) == 0) {
        CFDictionaryRef values = CFRetain(CFArrayGetValueAtIndex(entry, 1));
        pthread_mutex_unlock(&preferences_lock);
        CFRelease(name);
        return values;
    }
    pthread_mutex_unlock(&preferences_lock);
    CFDictionaryRef values = file_read(path, &info);
    if (values != nullptr) {
        version = version_of(&info);
        CFDataRef stamp = CFDataCreate(nullptr, (const UInt8 *)&version, sizeof(version));
        const void *pair[] = {stamp, values};
        entry = CFArrayCreate(nullptr, pair, 2, &kCFTypeArrayCallBacks);
        pthread_mutex_lock(&preferences_lock);
        CFDictionarySetValue(files, name, entry);
        pthread_mutex_unlock(&preferences_lock);
        CFRelease(entry);
        CFRelease(stamp);
    }
    CFRelease(name);
    return values ?: empty_values();
}

// MARK: - Searches

// The argument domain of the process: the -key value pairs of its command line.
static CFDictionaryRef arguments(void) {
    CFMutableDictionaryRef result = empty_values();
    int count = *_NSGetArgc();
    char **values = *_NSGetArgv();
    for (int index = 1; index + 1 < count; ++index) {
        const char *argument = values[index];
        if (argument[0] != '-' || argument[1] == '\0' || argument[1] == '-') {
            continue;
        }
        CFStringRef key = CFStringCreateWithCString(nullptr, argument + 1, kCFStringEncodingUTF8);
        CFDataRef text = CFDataCreate(nullptr, (const UInt8 *)values[index + 1], (CFIndex)strlen(values[index + 1]));
        CFPropertyListRef value = CFPropertyListCreateWithData(nullptr, text, kCFPropertyListImmutable, nullptr, nullptr);
        if (value == nullptr) {
            value = CFStringCreateWithCString(nullptr, values[index + 1], kCFStringEncodingUTF8);
        }
        if (key != nullptr && value != nullptr) {
            CFDictionarySetValue(result, key, value);
        }
        if (key != nullptr) {
            CFRelease(key);
        }
        if (value != nullptr) {
            CFRelease(value);
        }
        CFRelease(text);
        ++index;
    }
    return result;
}

// The suites that the process added to the domain of `application`.
static CFArrayRef suites_of(CFStringRef domain) {
    pthread_mutex_lock(&preferences_lock);
    CFArrayRef list = suites == nullptr ? nullptr : CFDictionaryGetValue(suites, domain);
    list = list != nullptr ? CFArrayCreateCopy(nullptr, list) : CFArrayCreate(nullptr, nullptr, 0, &kCFTypeArrayCallBacks);
    pthread_mutex_unlock(&preferences_lock);
    return list;
}

static CFPropertyListRef search_domain(preference_search *search, CFStringRef domain, CFStringRef key) {
    static const bool places[][2] = {{false, false}, {false, true}, {true, false}};
    for (size_t index = 0; index < sizeof(places) / sizeof(places[0]); ++index) {
        CFDictionaryRef values = domain_values(search, domain, places[index][0], places[index][1]);
        CFPropertyListRef value = CFDictionaryGetValue(values, key);
        if (value != nullptr) {
            CFRetain(value);
        }
        CFRelease(values);
        if (value != nullptr) {
            return value;
        }
    }
    return nullptr;
}

// MARK: - Interface

EXPORT CFPropertyListRef CFPreferencesCopyAppValue(CFStringRef key, CFStringRef application) {
    if (key == nullptr) {
        return nullptr;
    }
    CFStringRef domain = domain_name(application);
    CFStringRef current = current_application();
    CFPropertyListRef value = nullptr;
    if (CFEqual(domain, current)) {
        CFDictionaryRef command_line = arguments();
        value = CFDictionaryGetValue(command_line, key);
        if (value != nullptr) {
            CFRetain(value);
        }
        CFRelease(command_line);
    }
    CFRelease(current);
    preference_search search = {};
    if (value == nullptr) {
        value = search_domain(&search, domain, key);
    }
    CFArrayRef suites = suites_of(domain);
    for (CFIndex index = 0; value == nullptr && index < CFArrayGetCount(suites); ++index) {
        value = search_domain(&search, CFArrayGetValueAtIndex(suites, index), key);
    }
    CFRelease(suites);
    if (value == nullptr && !CFEqual(domain, CFSTR(GLOBAL_DOMAIN))) {
        value = search_domain(&search, CFSTR(GLOBAL_DOMAIN), key);
    }
    CFRelease(domain);
    return value;
}

// The value as a number: numbers, and strings of one.
static bool number_value(CFPropertyListRef value, double *number, bool *boolean) {
    if (value == nullptr) {
        return false;
    }
    if (CFGetTypeID(value) == CFBooleanGetTypeID()) {
        *boolean = CFBooleanGetValue(value);
        *number = *boolean;
        return true;
    }
    if (CFGetTypeID(value) == CFNumberGetTypeID()) {
        CFNumberGetValue(value, kCFNumberDoubleType, number);
        *boolean = *number != 0;
        return true;
    }
    if (CFGetTypeID(value) != CFStringGetTypeID()) {
        return false;
    }
    char text[64];
    if (!CFStringGetCString(value, text, sizeof(text), kCFStringEncodingUTF8)) {
        return false;
    }
    *number = strtod(text, nullptr);
    *boolean = strcasecmp(text, "yes") == 0 || strcasecmp(text, "true") == 0 || strtol(text, nullptr, 10) != 0;
    return true;
}

EXPORT Boolean CFPreferencesGetAppBooleanValue(CFStringRef key, CFStringRef application, Boolean *valid) {
    CFPropertyListRef value = CFPreferencesCopyAppValue(key, application);
    double number = 0;
    bool boolean = false;
    bool ok = number_value(value, &number, &boolean);
    if (value != nullptr) {
        CFRelease(value);
    }
    if (valid != nullptr) {
        *valid = ok;
    }
    return ok && boolean;
}

EXPORT CFIndex CFPreferencesGetAppIntegerValue(CFStringRef key, CFStringRef application, Boolean *valid) {
    CFPropertyListRef value = CFPreferencesCopyAppValue(key, application);
    double number = 0;
    bool boolean = false;
    bool ok = number_value(value, &number, &boolean);
    if (value != nullptr) {
        CFRelease(value);
    }
    if (valid != nullptr) {
        *valid = ok;
    }
    return ok ? (CFIndex)number : 0;
}

EXPORT void CFPreferencesSetAppValue(CFStringRef key, CFPropertyListRef value, CFStringRef application) {
    CFPreferencesSetValue(key, value, application, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
}

EXPORT void CFPreferencesAddSuitePreferencesToApp(CFStringRef application, CFStringRef suite) {
    if (suite == nullptr) {
        return;
    }
    CFStringRef domain = domain_name(application);
    pthread_mutex_lock(&preferences_lock);
    if (suites == nullptr) {
        suites = empty_values();
    }
    CFMutableArrayRef list = (CFMutableArrayRef)CFDictionaryGetValue(suites, domain);
    if (list == nullptr) {
        list = CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks);
        CFDictionarySetValue(suites, domain, list);
        CFRelease(list);
    }
    if (!CFArrayContainsValue(list, CFRangeMake(0, CFArrayGetCount(list)), suite)) {
        CFArrayAppendValue(list, suite);
    }
    pthread_mutex_unlock(&preferences_lock);
    CFRelease(domain);
}

EXPORT void CFPreferencesRemoveSuitePreferencesFromApp(CFStringRef application, CFStringRef suite) {
    if (suite == nullptr) {
        return;
    }
    CFStringRef domain = domain_name(application);
    pthread_mutex_lock(&preferences_lock);
    CFMutableArrayRef list = suites == nullptr ? nullptr : (CFMutableArrayRef)CFDictionaryGetValue(suites, domain);
    CFIndex index = list == nullptr ? kCFNotFound
                                    : CFArrayGetFirstIndexOfValue(list, CFRangeMake(0, CFArrayGetCount(list)), suite);
    if (index != kCFNotFound) {
        CFArrayRemoveValueAtIndex(list, index);
    }
    pthread_mutex_unlock(&preferences_lock);
    CFRelease(domain);
}

// Changes reach the files as they happen, so there is nothing left to write.
EXPORT Boolean CFPreferencesAppSynchronize(CFStringRef application) {
    (void)application;
    return true;
}

// Nothing manages the preferences of the container.
EXPORT Boolean CFPreferencesAppValueIsForced(CFStringRef key, CFStringRef application) {
    (void)key, (void)application;
    return false;
}

EXPORT CFPropertyListRef CFPreferencesCopyValue(CFStringRef key, CFStringRef application, CFStringRef user,
                                                CFStringRef host) {
    if (key == nullptr) {
        return nullptr;
    }
    CFStringRef domain = domain_name(application);
    CFDictionaryRef values = domain_values(&(preference_search){}, domain, any_user(user), current_host(host));
    CFRelease(domain);
    CFPropertyListRef value = CFDictionaryGetValue(values, key);
    if (value != nullptr) {
        CFRetain(value);
    }
    CFRelease(values);
    return value;
}

EXPORT CFDictionaryRef CFPreferencesCopyMultiple(CFArrayRef keys, CFStringRef application, CFStringRef user,
                                                 CFStringRef host) {
    CFStringRef domain = domain_name(application);
    CFDictionaryRef values = domain_values(&(preference_search){}, domain, any_user(user), current_host(host));
    CFRelease(domain);
    if (keys == nullptr) {
        return values;
    }
    CFMutableDictionaryRef selected = empty_values();
    for (CFIndex index = 0; index < CFArrayGetCount(keys); ++index) {
        CFStringRef key = CFArrayGetValueAtIndex(keys, index);
        CFPropertyListRef value = CFDictionaryGetValue(values, key);
        if (value != nullptr) {
            CFDictionarySetValue(selected, key, value);
        }
    }
    CFRelease(values);
    return selected;
}

EXPORT void CFPreferencesSetValue(CFStringRef key, CFPropertyListRef value, CFStringRef application,
                                  CFStringRef user, CFStringRef host) {
    if (key == nullptr) {
        return;
    }
    if (value == nullptr) {
        CFArrayRef removed = CFArrayCreate(nullptr, (const void **)&key, 1, &kCFTypeArrayCallBacks);
        domain_change(application, user, host, nullptr, removed);
        CFRelease(removed);
        return;
    }
    CFDictionaryRef set = CFDictionaryCreate(nullptr, (const void **)&key, &value, 1, &kCFTypeDictionaryKeyCallBacks,
                                             &kCFTypeDictionaryValueCallBacks);
    domain_change(application, user, host, set, nullptr);
    CFRelease(set);
}

EXPORT void CFPreferencesSetMultiple(CFDictionaryRef values, CFArrayRef removed, CFStringRef application,
                                     CFStringRef user, CFStringRef host) {
    domain_change(application, user, host, values, removed);
}

EXPORT Boolean CFPreferencesSynchronize(CFStringRef application, CFStringRef user, CFStringRef host) {
    (void)application, (void)user, (void)host;
    return true;
}

EXPORT CFArrayRef CFPreferencesCopyKeyList(CFStringRef application, CFStringRef user, CFStringRef host) {
    CFDictionaryRef values = CFPreferencesCopyMultiple(nullptr, application, user, host);
    CFIndex count = CFDictionaryGetCount(values);
    CFArrayRef list = nullptr;
    if (count > 0) {
        const void **keys = malloc(sizeof(void *) * (size_t)count);
        CFDictionaryGetKeysAndValues(values, keys, nullptr);
        list = CFArrayCreate(nullptr, keys, count, &kCFTypeArrayCallBacks);
        free(keys);
    }
    CFRelease(values);
    return list;
}
