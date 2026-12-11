// Preferences of the container live in property lists under its Library/Preferences directories, as cfprefsd keeps
// them on macOS. Every change goes to the file at once, so that every process reads what the others wrote.
#include "corefoundation.h"

#include <crt_externs.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define GLOBAL_DOMAIN ".GlobalPreferences"
#define HOST_UUID "00000000-0000-0000-0000-000000000000"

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

// The path of the file of a domain. The library reads and writes it as the process, through its own file system.
static bool domain_file(CFStringRef domain, bool all_users, bool by_host, char path[PATH_MAX]) {
    char name[PATH_MAX], directory[PATH_MAX];
    if (!CFStringGetFileSystemRepresentation(domain, name, sizeof(name))) {
        return false;
    }
    size_t length = strlen(name);
    bool plist = length > 6 && strcmp(name + length - 6, ".plist") == 0;
    if (name[0] == '/') {
        return snprintf(path, PATH_MAX, "%s%s", name, plist ? "" : ".plist") < PATH_MAX;
    }
    if (all_users) {
        strlcpy(directory, "/Library/Preferences", sizeof(directory));
    } else {
        guest_home(directory);
        strlcat(directory, "/Library/Preferences", sizeof(directory));
    }
    int written = by_host ? snprintf(path, PATH_MAX, "%s/ByHost/%s." HOST_UUID ".plist", directory, name)
                          : snprintf(path, PATH_MAX, "%s/%s.plist", directory, name);
    return written < PATH_MAX;
}

static CFMutableDictionaryRef empty_values(void) {
    return CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
}

// The values of a file, which a missing or broken file has none of.
static CFMutableDictionaryRef file_read(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    struct stat info;
    if (fd < 0 || fstat(fd, &info) != 0 || info.st_size <= 0) {
        if (fd >= 0) {
            close(fd);
        }
        return empty_values();
    }
    CFMutableDataRef data = CFDataCreateMutable(nullptr, 0);
    CFDataSetLength(data, (CFIndex)info.st_size);
    ssize_t total = 0;
    while (total < info.st_size) {
        ssize_t count = read(fd, CFDataGetMutableBytePtr(data) + total, (size_t)(info.st_size - total));
        if (count <= 0) {
            break;
        }
        total += count;
    }
    close(fd);
    CFDataSetLength(data, (CFIndex)total);
    CFPropertyListRef values =
        CFPropertyListCreateWithData(nullptr, data, kCFPropertyListMutableContainers, nullptr, nullptr);
    CFRelease(data);
    if (values != nullptr && CFGetTypeID(values) == CFDictionaryGetTypeID()) {
        return (CFMutableDictionaryRef)values;
    }
    if (values != nullptr) {
        CFRelease(values);
    }
    return empty_values();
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
    bool found = domain_file(domain, any_user(user), current_host(host), path);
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
    CFMutableDictionaryRef values = file_read(path);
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

static CFMutableDictionaryRef domain_values(CFStringRef domain, bool all_users, bool by_host) {
    char path[PATH_MAX];
    return domain_file(domain, all_users, by_host, path) ? file_read(path) : empty_values();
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

static CFTypeRef create_suites(void) {
    return CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
}

// The suites that the process added to the domain of `application`.
static CFArrayRef suites_of(CFStringRef domain) {
    CFMutableDictionaryRef suites = (CFMutableDictionaryRef)process_object(CFSTR("CFPreferences.suites"), create_suites);
    if (suites == nullptr) {
        return CFArrayCreate(nullptr, nullptr, 0, &kCFTypeArrayCallBacks);
    }
    objects_lock();
    CFArrayRef list = CFDictionaryGetValue(suites, domain);
    list = list != nullptr ? CFArrayCreateCopy(nullptr, list) : CFArrayCreate(nullptr, nullptr, 0, &kCFTypeArrayCallBacks);
    objects_unlock();
    return list;
}

static CFPropertyListRef search_domain(CFStringRef domain, CFStringRef key) {
    static const bool places[][2] = {{false, false}, {false, true}, {true, false}};
    for (size_t index = 0; index < sizeof(places) / sizeof(places[0]); ++index) {
        CFMutableDictionaryRef values = domain_values(domain, places[index][0], places[index][1]);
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
    if (value == nullptr) {
        value = search_domain(domain, key);
    }
    CFArrayRef suites = suites_of(domain);
    for (CFIndex index = 0; value == nullptr && index < CFArrayGetCount(suites); ++index) {
        value = search_domain(CFArrayGetValueAtIndex(suites, index), key);
    }
    CFRelease(suites);
    if (value == nullptr && !CFEqual(domain, CFSTR(GLOBAL_DOMAIN))) {
        value = search_domain(CFSTR(GLOBAL_DOMAIN), key);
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
    CFMutableDictionaryRef suites = (CFMutableDictionaryRef)process_object(CFSTR("CFPreferences.suites"), create_suites);
    if (suites == nullptr || suite == nullptr) {
        return;
    }
    CFStringRef domain = domain_name(application);
    objects_lock();
    CFMutableArrayRef list = (CFMutableArrayRef)CFDictionaryGetValue(suites, domain);
    if (list == nullptr) {
        list = CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks);
        CFDictionarySetValue(suites, domain, list);
        CFRelease(list);
    }
    if (!CFArrayContainsValue(list, CFRangeMake(0, CFArrayGetCount(list)), suite)) {
        CFArrayAppendValue(list, suite);
    }
    objects_unlock();
    CFRelease(domain);
}

EXPORT void CFPreferencesRemoveSuitePreferencesFromApp(CFStringRef application, CFStringRef suite) {
    CFMutableDictionaryRef suites = (CFMutableDictionaryRef)process_object(CFSTR("CFPreferences.suites"), create_suites);
    if (suites == nullptr || suite == nullptr) {
        return;
    }
    CFStringRef domain = domain_name(application);
    objects_lock();
    CFMutableArrayRef list = (CFMutableArrayRef)CFDictionaryGetValue(suites, domain);
    CFIndex index = list == nullptr ? kCFNotFound
                                    : CFArrayGetFirstIndexOfValue(list, CFRangeMake(0, CFArrayGetCount(list)), suite);
    if (index != kCFNotFound) {
        CFArrayRemoveValueAtIndex(list, index);
    }
    objects_unlock();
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
    CFMutableDictionaryRef values = domain_values(domain, any_user(user), current_host(host));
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
    CFMutableDictionaryRef values = domain_values(domain, any_user(user), current_host(host));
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
