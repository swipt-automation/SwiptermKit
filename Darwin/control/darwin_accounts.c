#include "darwin_directory.h"

#include <CommonCrypto/CommonKeyDerivation.h>
#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <uuid/uuid.h>

static CFPropertyListRef plist_read(int directory, const char *name) {
    int fd = openat(directory, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        return nullptr;
    }
    struct stat info;
    CFPropertyListRef plist = nullptr;
    if (fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0 && info.st_size < (16 << 20)) {
        uint8_t *bytes = malloc((size_t)info.st_size);
        if (read(fd, bytes, (size_t)info.st_size) == info.st_size) {
            CFDataRef data = CFDataCreateWithBytesNoCopy(nullptr, bytes, info.st_size, kCFAllocatorNull);
            plist = CFPropertyListCreateWithData(nullptr, data, kCFPropertyListMutableContainers, nullptr, nullptr);
            CFRelease(data);
        }
        free(bytes);
    }
    close(fd);
    if (plist != nullptr && CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
        CFRelease(plist);
        plist = nullptr;
    }
    return plist;
}

static CFArrayRef string_array(const char *value) {
    CFStringRef string = CFStringCreateWithCString(nullptr, value, kCFStringEncodingUTF8);
    CFArrayRef array = CFArrayCreate(nullptr, (const void **)&string, 1, &kCFTypeArrayCallBacks);
    CFRelease(string);
    return array;
}

static void record_set(CFMutableDictionaryRef record, const char *key, const char *value) {
    CFStringRef name = CFStringCreateWithCString(nullptr, key, kCFStringEncodingUTF8);
    CFArrayRef values = string_array(value);
    CFDictionarySetValue(record, name, values);
    CFRelease(values);
    CFRelease(name);
}

static void record_append(CFMutableDictionaryRef record, const char *key, const char *value) {
    CFStringRef name = CFStringCreateWithCString(nullptr, key, kCFStringEncodingUTF8);
    CFStringRef string = CFStringCreateWithCString(nullptr, value, kCFStringEncodingUTF8);
    CFTypeRef existing = CFDictionaryGetValue(record, name);
    CFMutableArrayRef values = existing != nullptr && CFGetTypeID(existing) == CFArrayGetTypeID()
                                   ? CFArrayCreateMutableCopy(nullptr, 0, existing)
                                   : CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks);
    if (!CFArrayContainsValue(values, CFRangeMake(0, CFArrayGetCount(values)), string)) {
        CFArrayAppendValue(values, string);
    }
    CFDictionarySetValue(record, name, values);
    CFRelease(values);
    CFRelease(string);
    CFRelease(name);
}

static CFDataRef shadow_hash(const char *password) {
    uint8_t salt[PBKDF2_SALT_SIZE];
    uint8_t entropy[PBKDF2_ENTROPY_SIZE];
    arc4random_buf(salt, sizeof(salt));
    CCKeyDerivationPBKDF(kCCPBKDF2, password, strlen(password), salt, sizeof(salt), kCCPRFHmacAlgSHA512,
                         PBKDF2_ITERATIONS, entropy, sizeof(entropy));
    CFMutableDictionaryRef pbkdf2 =
        CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDataRef salt_data = CFDataCreate(nullptr, salt, sizeof(salt));
    CFDataRef entropy_data = CFDataCreate(nullptr, entropy, sizeof(entropy));
    int rounds = PBKDF2_ITERATIONS;
    CFNumberRef iterations = CFNumberCreate(nullptr, kCFNumberIntType, &rounds);
    CFDictionarySetValue(pbkdf2, CFSTR("salt"), salt_data);
    CFDictionarySetValue(pbkdf2, CFSTR("entropy"), entropy_data);
    CFDictionarySetValue(pbkdf2, CFSTR("iterations"), iterations);
    CFRelease(salt_data);
    CFRelease(entropy_data);
    CFRelease(iterations);
    CFDictionaryRef hashes = CFDictionaryCreate(nullptr, (const void **)&(CFStringRef){CFSTR("SALTED-SHA512-PBKDF2")},
                                                (const void **)&pbkdf2, 1, &kCFTypeDictionaryKeyCallBacks,
                                                &kCFTypeDictionaryValueCallBacks);
    CFRelease(pbkdf2);
    CFDataRef data = CFPropertyListCreateData(nullptr, hashes, kCFPropertyListBinaryFormat_v1_0, 0, nullptr);
    CFRelease(hashes);
    return data;
}

static int record_write(const char *data_path, int fd, const char *kind, const char *name,
                        CFDictionaryRef record) {
    CFDataRef data = CFPropertyListCreateData(nullptr, record, kCFPropertyListBinaryFormat_v1_0, 0, nullptr);
    char temporary[NAME_MAX + 1];
    snprintf(temporary, sizeof(temporary), ".%s.%08x", name, arc4random());
    int file = openat(fd, temporary, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    int error = file < 0 ? errno : 0;
    if (error == 0) {
        size_t size = (size_t)CFDataGetLength(data);
        error = darwin_write_all(file, CFDataGetBytePtr(data), size);
        close(file);
        if (error == 0 && renameat(fd, temporary, fd, name) != 0) {
            error = errno;
        }
        if (error != 0) {
            unlinkat(fd, temporary, 0);
        }
    }
    CFRelease(data);
    if (error == 0) {
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s/%s", &DARWIN_DIRECTORY_PATH[1], kind, name);
        error = swipterm_darwin_data_set_attributes(data_path, path, 0, 0, S_IFREG | 0600);
    }
    return error;
}

int darwin_users_add(const char *data_path, const char *name, const char *real_name, uid_t uid, gid_t primary_gid,
                     const char *home, const char *shell, const char *password, bool administrator) {
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", data_path, &DARWIN_DIRECTORY_PATH[1]);
    int base = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (base < 0) {
        return errno;
    }
    int users = openat(base, "users", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int groups = openat(base, "groups", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    close(base);
    int error = users < 0 || groups < 0 ? errno : 0;
    char file[NAME_MAX + 1];
    uuid_t uuid;
    char uuid_text[37];
    uuid_generate_random(uuid);
    uuid_unparse_upper(uuid, uuid_text);
    if (error == 0) {
        CFMutableDictionaryRef record =
            CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        char number[16];
        record_set(record, "name", name);
        record_set(record, "realname", real_name);
        snprintf(number, sizeof(number), "%u", uid);
        record_set(record, "uid", number);
        snprintf(number, sizeof(number), "%u", primary_gid);
        record_set(record, "gid", number);
        record_set(record, "home", home);
        record_set(record, "shell", shell);
        record_set(record, "generateduid", uuid_text);
        record_set(record, "passwd", "********");
        if (password != nullptr) {
            CFDataRef hash = shadow_hash(password);
            CFArrayRef values = CFArrayCreate(nullptr, (const void **)&hash, 1, &kCFTypeArrayCallBacks);
            CFDictionarySetValue(record, CFSTR("ShadowHashData"), values);
            CFRelease(values);
            CFRelease(hash);
        }
        snprintf(file, sizeof(file), "%s.plist", name);
        error = record_write(data_path, users, "users", file, record);
        CFRelease(record);
    }
    if (error == 0 && administrator) {
        CFMutableDictionaryRef group = (CFMutableDictionaryRef)plist_read(groups, "admin.plist");
        if (group == nullptr) {
            error = ENOENT;
        } else {
            record_append(group, "users", name);
            record_append(group, "groupmembers", uuid_text);
            error = record_write(data_path, groups, "groups", "admin.plist", group);
            CFRelease(group);
        }
    }
    if (users >= 0) {
        close(users);
    }
    if (groups >= 0) {
        close(groups);
    }
    return error;
}
