#include "control/data.h"

#include "control/files.h"
#include "shared/container.h"
#include "shared/directory.h"
#include "shared/files.h"

#include <errno.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>
#include <uuid/uuid.h>

static void record_path(char path[PATH_MAX], const char *kind, const char *name) {
    snprintf(path, PATH_MAX, "%s/%s/%s.plist", &DARWIN_DIRECTORY_PATH[1], kind, name);
}

static CFMutableDictionaryRef record_read(darwin_container *container, const char *kind, const char *name) {
    char relative[PATH_MAX];
    char path[PATH_MAX];
    record_path(relative, kind, name);
    snprintf(path, sizeof(path), "%s/%s", container->data_path, relative);
    void *bytes;
    size_t size;
    if (darwin_map_file(path, &bytes, &size) != 0) {
        return nullptr;
    }
    CFDataRef data = CFDataCreateWithBytesNoCopy(nullptr, bytes, (CFIndex)size, kCFAllocatorNull);
    CFPropertyListRef plist =
        CFPropertyListCreateWithData(nullptr, data, kCFPropertyListMutableContainers, nullptr, nullptr);
    CFRelease(data);
    munmap(bytes, size);
    if (plist != nullptr && CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
        CFRelease(plist);
        return nullptr;
    }
    return (CFMutableDictionaryRef)plist;
}

static int record_write(darwin_container *container, const char *kind, const char *name, CFDictionaryRef record) {
    char path[PATH_MAX];
    record_path(path, kind, name);
    CFDataRef data = CFPropertyListCreateData(nullptr, record, kCFPropertyListBinaryFormat_v1_0, 0, nullptr);
    int error =
        darwin_file_provide(container->data_lock, path, CFDataGetBytePtr(data), (size_t)CFDataGetLength(data), 0600);
    CFRelease(data);
    return error ?: swipterm_darwin_data_set_attributes(container->data_path, path, 0, 0, 0600);
}

static void record_append(CFMutableDictionaryRef record, CFStringRef key, const char *value) {
    CFTypeRef existing = CFDictionaryGetValue(record, key);
    CFMutableArrayRef values = existing != nullptr && CFGetTypeID(existing) == CFArrayGetTypeID()
                                   ? CFArrayCreateMutableCopy(nullptr, 0, existing)
                                   : CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks);
    CFStringRef string = CFStringCreateWithCString(nullptr, value, kCFStringEncodingUTF8);
    if (!CFArrayContainsValue(values, CFRangeMake(0, CFArrayGetCount(values)), string)) {
        CFArrayAppendValue(values, string);
    }
    CFDictionarySetValue(record, key, values);
    CFRelease(string);
    CFRelease(values);
}

static int user_add(darwin_container *container, const char *name, const char *real_name, uid_t uid, gid_t primary_gid,
                    const char *home, const char *shell, const char *uuid, const char *password) {
    CFMutableDictionaryRef record =
        CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    char number[16];
    record_append(record, CFSTR("name"), name);
    record_append(record, CFSTR("realname"), real_name);
    snprintf(number, sizeof(number), "%u", uid);
    record_append(record, CFSTR("uid"), number);
    snprintf(number, sizeof(number), "%u", primary_gid);
    record_append(record, CFSTR("gid"), number);
    record_append(record, CFSTR("home"), home);
    record_append(record, CFSTR("shell"), shell);
    record_append(record, CFSTR("generateduid"), uuid);
    record_append(record, CFSTR("passwd"), "********");
    CFDataRef hash = password == nullptr ? nullptr : shadow_hash(password);
    if (hash != nullptr) {
        CFArrayRef values = CFArrayCreate(nullptr, (const void **)&hash, 1, &kCFTypeArrayCallBacks);
        CFDictionarySetValue(record, CFSTR("ShadowHashData"), values);
        CFRelease(values);
        CFRelease(hash);
    }
    int error = password != nullptr && hash == nullptr ? EIO : record_write(container, "users", name, record);
    CFRelease(record);
    return error;
}

static int administrator_add(darwin_container *container, const char *name, const char *uuid) {
    CFMutableDictionaryRef group = record_read(container, "groups", "admin");
    if (group == nullptr) {
        return ENOENT;
    }
    record_append(group, CFSTR("users"), name);
    record_append(group, CFSTR("groupmembers"), uuid);
    int error = record_write(container, "groups", "admin", group);
    CFRelease(group);
    return error;
}

int darwin_users_add(darwin_container *container, const char *name, const char *real_name, uid_t uid, gid_t primary_gid,
                     const char *home, const char *shell, const char *password, bool administrator) {
    char path[PATH_MAX];
    record_path(path, "users", name);
    if (faccessat(container->data_lock, path, F_OK, 0) == 0) {
        return EEXIST;
    }
    uuid_t uuid;
    uuid_string_t uuid_text;
    uuid_generate_random(uuid);
    uuid_unparse_upper(uuid, uuid_text);
    int error = user_add(container, name, real_name, uid, primary_gid, home, shell, uuid_text, password);
    return error != 0 || !administrator ? error : administrator_add(container, name, uuid_text);
}
