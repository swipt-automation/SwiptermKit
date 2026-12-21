#include "codesign.h"

#include <CommonCrypto/CommonDigest.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

static const char signature_name[] = "_CodeSignature";
static const char *const components[] = {"CodeDirectory", "CodeRequirements", "CodeResources", "CodeSignature"};

typedef struct {
    const char *pattern;
    int weight[2];
    const char *attribute;
} resource_rule;

static const resource_rule rules[] = {
    {"^version.plist$", {0, -1}, nullptr},
    {"^Resources/", {0, 20}, nullptr},
    {"^Resources/.*\\.lproj/", {1000, 1000}, "optional"},
    {"^Resources/Base\\.lproj/", {1010, 1010}, nullptr},
    {"^Resources/.*\\.lproj/locversion.plist$", {1100, 1100}, "omit"},
    {"^.*", {-1, 0}, nullptr},
    {"^[^/]+$", {-1, 10}, "nested"},
    {"^(Frameworks|SharedFrameworks|PlugIns|Plug-ins|XPCServices|Helpers|MacOS|Library/"
     "(Automator|Spotlight|LoginItems))/",
     {-1, 10},
     "nested"},
    {".*\\.dSYM($|/)", {-1, 11}, nullptr},
    {"^(.*/)?\\.DS_Store$", {-1, 2000}, "omit"},
    {"^Info\\.plist$", {-1, 20}, "omit"},
    {"^version\\.plist$", {-1, 20}, nullptr},
    {"^embedded\\.provisionprofile$", {-1, 20}, nullptr},
    {"^PkgInfo$", {-1, 20}, "omit"},
};

static CFDataRef resource_directory(CFMutableDictionaryRef files[2]) {
    CFMutableDictionaryRef envelope =
        CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    for (int version = 0; version < 2; ++version) {
        CFMutableDictionaryRef table =
            CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        for (size_t index = 0; index < sizeof(rules) / sizeof(rules[0]); ++index) {
            const resource_rule *rule = &rules[index];
            double weight = rule->weight[version];
            if (weight < 0) {
                continue;
            }
            CFStringRef pattern = CFStringCreateWithCString(nullptr, rule->pattern, kCFStringEncodingUTF8);
            if (weight == 0) {
                CFDictionarySetValue(table, pattern, kCFBooleanTrue);
            } else {
                CFNumberRef number = CFNumberCreate(nullptr, kCFNumberDoubleType, &weight);
                CFStringRef attribute = rule->attribute == nullptr ? nullptr
                                                                   : CFStringCreateWithCString(nullptr, rule->attribute,
                                                                                               kCFStringEncodingUTF8);
                const void *keys[] = {CFSTR("weight"), attribute};
                const void *values[] = {number, kCFBooleanTrue};
                CFDictionaryRef entry =
                    CFDictionaryCreate(nullptr, keys, values, attribute == nullptr ? 1 : 2,
                                       &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
                CFDictionarySetValue(table, pattern, entry);
                CFRelease(entry);
                if (attribute != nullptr) {
                    CFRelease(attribute);
                }
                CFRelease(number);
            }
            CFRelease(pattern);
        }
        CFDictionarySetValue(envelope, version == 0 ? CFSTR("files") : CFSTR("files2"), files[version]);
        CFDictionarySetValue(envelope, version == 0 ? CFSTR("rules") : CFSTR("rules2"), table);
        CFRelease(table);
    }
    CFDataRef data = CFPropertyListCreateData(nullptr, envelope, kCFPropertyListXMLFormat_v1_0, 0, nullptr);
    CFRelease(envelope);
    return data;
}

static bool executable_header(const uint8_t *data, size_t size) {
    if (size >= 2 && data[0] == '#' && data[1] == '!') {
        return true;
    }
    if (size < 4) {
        return false;
    }
    switch (read_be32(data)) {
    case MH_MAGIC:
    case MH_CIGAM:
    case MH_MAGIC_64:
    case MH_CIGAM_64:
    case FAT_MAGIC:
    case FAT_CIGAM:
    case FAT_MAGIC_64:
    case FAT_CIGAM_64:
        return true;
    default:
        return false;
    }
}

static int seal_file(int fd, const char *path, CFMutableDictionaryRef files[2], bool strip, failure *failure) {
    CC_SHA1_CTX sha1;
    CC_SHA256_CTX sha256;
    CC_SHA1_Init(&sha1);
    CC_SHA256_Init(&sha256);
    uint8_t bytes[32768];
    bool first = true;
    ssize_t count;
    while ((count = read(fd, bytes, sizeof(bytes))) > 0) {
        if (first && executable_header(bytes, (size_t)count)) {
            return fail_detail(failure, errSecCSUnimplemented, "executable resource: %s", path);
        }
        first = false;
        CC_SHA1_Update(&sha1, bytes, (CC_LONG)count);
        CC_SHA256_Update(&sha256, bytes, (CC_LONG)count);
    }
    if (count < 0) {
        return fail(failure, errno);
    }
    const char *name = strrchr(path, '/') + 1;
    const char *localized = strstr(path, ".lproj/");
    if (localized != nullptr && strcmp(localized, ".lproj/locversion.plist") == 0) {
        return 0;
    }
    if (strip) {
        const char *attributes[] = {XATTR_FINDERINFO_NAME, XATTR_RESOURCEFORK_NAME};
        for (size_t index = 0; index < 2; ++index) {
            if (fgetxattr(fd, attributes[index], nullptr, 0, 0, 0) >= 0) {
                if (fremovexattr(fd, attributes[index], 0) != 0) {
                    return fail(failure, errno);
                }
            } else if (errno != ENOATTR && errno != ENOTSUP) {
                return fail(failure, errno);
            }
        }
    }
    CFStringRef key = CFStringCreateWithCString(nullptr, path, kCFStringEncodingUTF8);
    if (key == nullptr || CFDictionaryContainsKey(files[0], key)) {
        if (key != nullptr) {
            CFRelease(key);
        }
        return fail(failure, errSecCSBadResource);
    }
    bool optional =
        localized != nullptr && strncmp(path, "Resources/Base.lproj/", sizeof("Resources/Base.lproj/") - 1) != 0;
    uint8_t old_hash[CC_SHA1_DIGEST_LENGTH];
    uint8_t hash[CC_SHA256_DIGEST_LENGTH];
    CC_SHA1_Final(old_hash, &sha1);
    CC_SHA256_Final(hash, &sha256);
    for (int version = 0; version < 2; ++version) {
        if (version == 1 && strcmp(name, ".DS_Store") == 0) {
            continue;
        }
        CFDataRef data = version == 0 ? CFDataCreate(nullptr, old_hash, sizeof(old_hash))
                                      : CFDataCreate(nullptr, hash, sizeof(hash));
        if (version == 0 && !optional) {
            CFDictionarySetValue(files[version], key, data);
        } else {
            const void *keys[] = {version == 0 ? CFSTR("hash") : CFSTR("hash2"), CFSTR("optional")};
            const void *values[] = {data, kCFBooleanTrue};
            CFDictionaryRef value =
                CFDictionaryCreate(nullptr, keys, values, optional ? 2 : 1, &kCFTypeDictionaryKeyCallBacks,
                                   &kCFTypeDictionaryValueCallBacks);
            CFDictionarySetValue(files[version], key, value);
            CFRelease(value);
        }
        CFRelease(data);
    }
    CFRelease(key);
    return 0;
}

static int scan_resources(int parent, const char *name, const char *path, CFMutableDictionaryRef files[2], bool strip,
                          failure *failure) {
    int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (fd < 0) {
        return fail(failure, errno);
    }
    DIR *dir = fdopendir(fd);
    if (dir == nullptr) {
        int error = errno;
        close(fd);
        return fail(failure, error);
    }
    int status = 0;
    while (status == 0) {
        errno = 0;
        const struct dirent *entry = readdir(dir);
        if (entry == nullptr) {
            if (errno != 0) {
                status = fail(failure, errno);
            }
            break;
        }
        const char *child = entry->d_name;
        if (strcmp(child, ".") == 0 || strcmp(child, "..") == 0) {
            continue;
        }
        char relative[PATH_MAX];
        if (snprintf(relative, sizeof(relative), "%s/%s", path, child) >= (int)sizeof(relative)) {
            status = fail(failure, ENAMETOOLONG);
            break;
        }
        struct stat info;
        if (fstatat(fd, child, &info, AT_SYMLINK_NOFOLLOW) != 0) {
            status = fail(failure, errno);
        } else if (S_ISDIR(info.st_mode)) {
            const char *extension = strrchr(child, '.');
            if (extension != nullptr &&
                (strcasecmp(extension, ".bundle") == 0 || strcasecmp(extension, ".app") == 0 ||
                 strcasecmp(extension, ".appex") == 0 || strcasecmp(extension, ".framework") == 0 ||
                 strcasecmp(extension, ".xpc") == 0 || strcasecmp(extension, ".plugin") == 0)) {
                status = fail_detail(failure, errSecCSUnimplemented, "nested bundle: %s", relative);
            } else {
                status = scan_resources(fd, child, relative, files, strip, failure);
            }
        } else if (!S_ISREG(info.st_mode) || (info.st_mode & 0111) != 0) {
            status = fail_detail(failure, errSecCSUnimplemented, "unsupported resource: %s", relative);
        } else {
            int input = openat(fd, child, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
            if (input < 0) {
                status = fail(failure, errno);
            } else {
                status = seal_file(input, relative, files, strip, failure);
                close(input);
            }
        }
    }
    closedir(dir);
    return status;
}

static int check_layout(int fd, const char *const names[], size_t count, failure *failure) {
    int copy = dup(fd);
    if (copy < 0) {
        return fail(failure, errno);
    }
    DIR *listing = fdopendir(copy);
    if (listing == nullptr) {
        int error = errno;
        close(copy);
        return fail(failure, error);
    }
    int status = 0;
    for (;;) {
        errno = 0;
        const struct dirent *entry = readdir(listing);
        if (entry == nullptr) {
            if (errno != 0) {
                status = fail(failure, errno);
            }
            break;
        }
        const char *name = entry->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
            continue;
        }
        size_t index = 0;
        while (index < count && strcmp(name, names[index]) != 0) {
            ++index;
        }
        if (index == count) {
            status = fail_detail(failure, errSecCSUnimplemented, "unsupported resource bundle entry: %s", name);
            break;
        }
    }
    closedir(listing);
    return status;
}

static int read_component(int directory, const char *name, CFDataRef *data, failure *failure) {
    int fd = openat(directory, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        return fail(failure, errno);
    }
    struct stat info;
    if (fstat(fd, &info) != 0) {
        int error = errno;
        close(fd);
        return fail(failure, error);
    }
    if (!S_ISREG(info.st_mode) || (info.st_mode & 0111) != 0 || info.st_size <= 0 || info.st_size > UINT32_MAX) {
        close(fd);
        return fail(failure, errSecCSBadObjectFormat);
    }
    CFMutableDataRef raw = CFDataCreateMutable(nullptr, 0);
    uint8_t bytes[8192];
    ssize_t count;
    while ((count = read(fd, bytes, sizeof(bytes))) > 0) {
        CFDataAppendBytes(raw, bytes, count);
    }
    int error = count < 0 ? errno : 0;
    close(fd);
    if (error != 0) {
        CFRelease(raw);
        return fail(failure, error);
    }
    *data = raw;
    return 0;
}

static int read_info(resource_bundle *bundle, failure *failure) {
    int status = read_component(bundle->contents, "Info.plist", &bundle->info, failure);
    if (status != 0) {
        return status;
    }
    CFPropertyListRef plist =
        CFPropertyListCreateWithData(nullptr, bundle->info, kCFPropertyListImmutable, nullptr, nullptr);
    if (plist == nullptr || CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
        if (plist != nullptr) {
            CFRelease(plist);
        }
        return fail(failure, errSecCSBadDictionaryFormat);
    }
    CFTypeRef type = CFDictionaryGetValue(plist, CFSTR("CFBundlePackageType"));
    CFTypeRef identifier = CFDictionaryGetValue(plist, kCFBundleIdentifierKey);
    if (type == nullptr || !CFEqual(type, CFSTR("BNDL")) || CFDictionaryContainsKey(plist, kCFBundleExecutableKey) ||
        CFDictionaryContainsKey(plist, CFSTR("MainHTML"))) {
        status = fail_detail(failure, errSecCSUnimplemented, "only pure resource bundles can be signed");
    } else if (identifier == nullptr || CFGetTypeID(identifier) != CFStringGetTypeID() ||
               CFStringGetLength(identifier) == 0) {
        status = fail(failure, errSecCSBadDictionaryFormat);
    } else {
        CFIndex length = CFStringGetMaximumSizeForEncoding(CFStringGetLength(identifier), kCFStringEncodingUTF8) + 1;
        bundle->identifier = malloc((size_t)length);
        if (bundle->identifier == nullptr ||
            !CFStringGetCString(identifier, bundle->identifier, length, kCFStringEncodingUTF8)) {
            status = fail(failure, errSecCSBadDictionaryFormat);
        }
    }
    CFRelease(plist);
    return status;
}

static int check_signature(int fd, failure *failure) {
    int status = check_layout(fd, components, sizeof(components) / sizeof(components[0]), failure);
    for (size_t index = 0; status == 0 && index < sizeof(components) / sizeof(components[0]); ++index) {
        struct stat info;
        if (fstatat(fd, components[index], &info, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(info.st_mode) ||
            (strcmp(components[index], "CodeSignature") == 0 && info.st_size != 0)) {
            status = fail_detail(failure, errSecCSUnimplemented, "cannot replace this bundle signature");
        }
    }
    if (status != 0) {
        return status;
    }
    CFDataRef data;
    status = read_component(fd, "CodeDirectory", &data, failure);
    if (status == 0) {
        code_directory directory;
        if (code_directory_parse(CFDataGetBytePtr(data), (size_t)CFDataGetLength(data), &directory) != 0 ||
            !(directory.flags & CS_ADHOC) || !code_directory_slot_present(&directory, -CSSLOT_RESOURCEDIR)) {
            status = fail_detail(failure, errSecCSUnimplemented, "not an ad hoc resource bundle signature");
        }
        CFRelease(data);
    }
    return status;
}

int resource_bundle_open(resource_bundle *bundle, const char *path, const sign_options *options, failure *failure) {
    size_t length = strlen(path);
    while (length != 0 && path[length - 1] == '/') {
        --length;
    }
    if (length < 7 || strncasecmp(path + length - 7, ".bundle", 7) != 0) {
        return fail_detail(failure, errSecCSUnimplemented, "only pure resource bundles can be signed");
    }
    int root = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (root < 0) {
        return fail(failure, errno);
    }
    const char *root_names[] = {"Contents"};
    int status = check_layout(root, root_names, 1, failure);
    if (status == 0) {
        bundle->contents = openat(root, "Contents", O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        if (bundle->contents < 0) {
            status = fail(failure, errno);
        }
    }
    close(root);
    if (status != 0) {
        return status;
    }
    const char *content_names[] = {"Info.plist", "Resources", signature_name};
    status = check_layout(bundle->contents, content_names, 3, failure);
    if (status != 0) {
        return status;
    }
    status = read_info(bundle, failure);
    if (status != 0) {
        return status;
    }
    int previous = openat(bundle->contents, signature_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (previous >= 0) {
        status = check_signature(previous, failure);
        close(previous);
        if (status != 0) {
            return status;
        }
        if (!options->force) {
            return fail_detail(failure, errSecCSSignatureFailed, "is already signed");
        }
        bundle->signed_before = true;
        fprintf(stderr, "%s: replacing existing signature\n", path);
    } else if (errno != ENOENT) {
        return fail(failure, errno);
    }
    CFMutableDictionaryRef files[2];
    for (int version = 0; version < 2; ++version) {
        files[version] =
            CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    }
    status = scan_resources(bundle->contents, "Resources", "Resources", files,
                            options->strip_xattrs && !options->dryrun, failure);
    if (status == 0) {
        bundle->resources = resource_directory(files);
        if (bundle->resources == nullptr) {
            status = fail(failure, errSecCSResourceDirectoryFailed);
        }
    }
    CFRelease(files[0]);
    CFRelease(files[1]);
    return status;
}

int resource_bundle_write(const resource_bundle *bundle, const buffer *directory, const uint8_t *requirements,
                          size_t requirements_size, failure *failure) {
    const uint8_t *data[] = {directory->data, requirements, CFDataGetBytePtr(bundle->resources), nullptr};
    size_t sizes[] = {directory->size, requirements_size, (size_t)CFDataGetLength(bundle->resources), 0};
    char temporary[48];
    snprintf(temporary, sizeof(temporary), ".codesign-%08x%08x", arc4random(), arc4random());
    if (mkdirat(bundle->contents, temporary, 0755) != 0) {
        return fail(failure, errno);
    }
    int stage = openat(bundle->contents, temporary, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    int error = stage < 0 ? errno : 0;
    for (size_t index = 0; error == 0 && index < sizeof(components) / sizeof(components[0]); ++index) {
        int file = openat(stage, components[index], O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
        if (file < 0) {
            error = errno;
            break;
        }
        size_t offset = 0;
        while (offset < sizes[index]) {
            ssize_t count = write(file, data[index] + offset, sizes[index] - offset);
            if (count <= 0) {
                error = count < 0 ? errno : EIO;
                break;
            }
            offset += (size_t)count;
        }
        if (close(file) != 0 && error == 0) {
            error = errno;
        }
    }
    if (stage >= 0) {
        close(stage);
    }
    if (error == 0 && renameatx_np(bundle->contents, temporary, bundle->contents, signature_name,
                                   bundle->signed_before ? RENAME_SWAP : RENAME_EXCL) != 0) {
        error = errno;
    }
    if (error != 0 || bundle->signed_before) {
        int cleanup = openat(bundle->contents, temporary, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        if (cleanup >= 0) {
            for (size_t index = 0; index < sizeof(components) / sizeof(components[0]); ++index) {
                unlinkat(cleanup, components[index], 0);
            }
            close(cleanup);
        }
        if (unlinkat(bundle->contents, temporary, AT_REMOVEDIR) != 0 && error == 0) {
            error = errno;
        }
    }
    return error == 0 ? 0 : fail(failure, error);
}

void resource_bundle_close(resource_bundle *bundle) {
    if (bundle->contents >= 0) {
        close(bundle->contents);
    }
    free(bundle->identifier);
    if (bundle->info != nullptr) {
        CFRelease(bundle->info);
    }
    if (bundle->resources != nullptr) {
        CFRelease(bundle->resources);
    }
}
