// What Foundation of the host does by itself instead of asking the kernel, whose calls runner/filesystem/host_calls.c
// answers.
#include "runner/filesystem/foundation.h"

#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/resolve.h"
#include "runner/loader/host.h"
#include "runner/loader/image.h"
#include "runner/runtime.h"
#include "shared/directory.h"

#import <Foundation/Foundation.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <errno.h>
#include <libgen.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>

char *shim_realpath(const char *path, char *resolved);

// MARK: - Runtime Foundation bindings

// Runner and worker link only -lobjc (-fno-autolink), so classes and string constants are resolved at runtime.
static struct {
    Class NSData;
    Class NSDictionary;
    Class NSError;
    Class NSFileManager;
    Class NSMutableData;
    Class NSMutableDictionary;
    Class NSNumber;
    Class NSPropertyListSerialization;
    Class NSString;
    Class NSURL;

    __unsafe_unretained NSString *NSCocoaErrorDomain;
    __unsafe_unretained NSString *NSPOSIXErrorDomain;
    __unsafe_unretained NSString *NSUnderlyingErrorKey;
    __unsafe_unretained NSString *NSFilePathErrorKey;

    __unsafe_unretained NSString *NSFileOwnerAccountID;
    __unsafe_unretained NSString *NSFileGroupOwnerAccountID;
    __unsafe_unretained NSString *NSFileOwnerAccountName;
    __unsafe_unretained NSString *NSFileGroupOwnerAccountName;

    __unsafe_unretained NSString *NSURLNameKey;
    __unsafe_unretained NSString *NSURLLocalizedNameKey;
    __unsafe_unretained NSString *NSURLIsRegularFileKey;
    __unsafe_unretained NSString *NSURLIsDirectoryKey;
    __unsafe_unretained NSString *NSURLIsPackageKey;
    __unsafe_unretained NSString *NSURLPathKey;
    __unsafe_unretained NSString *NSURLCanonicalPathKey;
    __unsafe_unretained NSString *NSURLTypeIdentifierKey;
    __unsafe_unretained NSString *NSURLContentTypeKey;
} fc;

static NSString *load_constant(const char *name) {
    void *symbol = dlsym(RTLD_DEFAULT, name);
    return symbol != nullptr ? *(NSString * __unsafe_unretained *)symbol : nil;
}

static bool vfs_ready(void) {
    return atomic_load(&darwin_runtime.vfs.mounts) != nullptr && darwin_runtime.run_path[0] != '\0';
}

static const char *alias_from_path(NSString *path, char buffer[PATH_MAX]) {
    if (!vfs_ready() || path == nil || path.length == 0) {
        return nullptr;
    }
    if (![path getFileSystemRepresentation:buffer maxLength:PATH_MAX]) {
        return nullptr;
    }
    return darwin_host_path_alias(buffer);
}

static const char *alias_from_url(NSURL *url, char buffer[PATH_MAX]) {
    if (!vfs_ready() || url == nil || !url.isFileURL) {
        return nullptr;
    }
    if (![url getFileSystemRepresentation:buffer maxLength:PATH_MAX]) {
        return nullptr;
    }
    return darwin_host_path_alias(buffer);
}

static NSString *ns_string(const char *text) {
    return text != nullptr ? [fc.NSString stringWithUTF8String:text] : nil;
}

static NSString *alias_string_for_guest(const char *guest) {
    char host[PATH_MAX];
    if (!darwin_guest_path_alias(guest, host)) {
        return nil;
    }
    return ns_string(host);
}

static NSURL *alias_url_for_guest(const char *guest, bool is_dir) {
    char host[PATH_MAX];
    if (!darwin_guest_path_alias(guest, host)) {
        return nil;
    }
    return [fc.NSURL fileURLWithFileSystemRepresentation:host isDirectory:is_dir relativeToURL:nil];
}

static void set_cocoa_error(NSError *__autoreleasing *error, NSInteger code, NSString *path, NSError *cause) {
    if (error == nullptr) {
        return;
    }
    NSMutableDictionary *info = [fc.NSMutableDictionary dictionary];
    if (cause != nil) {
        info[fc.NSUnderlyingErrorKey] = cause;
    }
    if (path != nil) {
        info[fc.NSFilePathErrorKey] = path;
    }
    *error = [fc.NSError errorWithDomain:fc.NSCocoaErrorDomain code:code userInfo:info];
}

static void set_error(NSError *__autoreleasing *error, int err, NSString *path) {
    NSInteger code = NSFileReadUnknownError;
    switch (err) {
    case ENOENT:
        code = NSFileReadNoSuchFileError;
        break;
    case EACCES:
    case EPERM:
        code = NSFileReadNoPermissionError;
        break;
    case ENAMETOOLONG:
    case EINVAL:
        code = NSFileReadInvalidFileNameError;
        break;
    }
    set_cocoa_error(error, code, path, [fc.NSError errorWithDomain:fc.NSPOSIXErrorDomain code:err userInfo:nil]);
}

static bool join_path(const char *parent, const char *name, char out[DARWIN_PATH_MAX]) {
    size_t len = strlen(parent);
    while (len > 1 && parent[len - 1] == '/') {
        --len;
    }
    int written = len == 1 && parent[0] == '/' ? snprintf(out, DARWIN_PATH_MAX, "/%s", name)
                                               : snprintf(out, DARWIN_PATH_MAX, "%.*s/%s", (int)len, parent, name);
    if (written < 0 || written >= DARWIN_PATH_MAX) {
        errno = ENAMETOOLONG;
        return false;
    }
    return true;
}

static bool parent_path(const char *path, char out[DARWIN_PATH_MAX]) {
    char copy[DARWIN_PATH_MAX];
    if (strlcpy(copy, path, sizeof(copy)) >= sizeof(copy)) {
        errno = ENAMETOOLONG;
        return false;
    }
    if (dirname_r(copy, out) == nullptr) {
        return false;
    }
    return true;
}

static const char *base_name(const char *path, char scratch[DARWIN_PATH_MAX]) {
    size_t len = strlcpy(scratch, path, DARWIN_PATH_MAX);
    if (len >= DARWIN_PATH_MAX) {
        len = DARWIN_PATH_MAX - 1;
    }
    while (len > 1 && scratch[len - 1] == '/') {
        scratch[--len] = '\0';
    }
    if (len == 1 && scratch[0] == '/') {
        return "/";
    }
    const char *slash = strrchr(scratch, '/');
    return slash != nullptr ? slash + 1 : scratch;
}

static bool key_equals(NSString *a, NSString *b) {
    return a != nil && b != nil && (a == b || [a isEqualToString:b]);
}

static bool resolve_symlinks_guest(const char *guest, char out[DARWIN_PATH_MAX]) {
    if (shim_realpath(guest, out) != nullptr) {
        return true;
    }
    char prefix[DARWIN_PATH_MAX];
    if (strlcpy(prefix, guest, sizeof(prefix)) >= sizeof(prefix)) {
        return false;
    }
    size_t end = strlen(prefix);
    while (end > 1 && prefix[end - 1] == '/') {
        prefix[--end] = '\0';
    }
    for (char *slash = strrchr(prefix, '/'); slash != nullptr && slash != prefix; slash = strrchr(prefix, '/')) {
        *slash = '\0';
        char resolved[DARWIN_PATH_MAX];
        if (shim_realpath(prefix, resolved) != nullptr) {
            const char *rest = guest + (slash - prefix);
            return snprintf(out, DARWIN_PATH_MAX, "%s%s", strcmp(resolved, "/") == 0 ? "" : resolved, rest) <
                   DARWIN_PATH_MAX;
        }
    }
    return strlcpy(out, guest, DARWIN_PATH_MAX) < DARWIN_PATH_MAX;
}

static void swizzle(Class cls, SEL selector, IMP replacement, IMP *original_out, bool is_class) {
    if (cls == Nil) {
        return;
    }
    Class target = is_class ? object_getClass(cls) : cls;
    Method method = class_getInstanceMethod(target, selector);
    if (method == nullptr) {
        return;
    }
    *original_out = method_getImplementation(method);
    if (!class_addMethod(target, selector, replacement, method_getTypeEncoding(method))) {
        method_setImplementation(method, replacement);
    }
}

// MARK: - Types

static const struct {
    const char *extension;
    const char *uti;
} known_package_types[] = {
    {"app", "com.apple.application-bundle"},
    {"appex", "com.apple.application-and-system-extension"},
    {"bundle", "com.apple.generic-bundle"},
    {"dsym", "com.apple.xcode.dsym"},
    {"framework", "com.apple.framework"},
    {"kext", "com.apple.kernel-extension"},
    {"pkg", "com.apple.installer-package"},
    {"playground", "com.apple.dt.playground"},
    {"plugin", "com.apple.plugin"},
    {"rtfd", "com.apple.rtfd"},
    {"xcassets", "com.apple.xcode.asset-catalog"},
    {"xcodeproj", "com.apple.xcode.project"},
    {"xcworkspace", "com.apple.dt.document.workspace"},
    {"xpc", "com.apple.xpc-service"},
};

static const struct {
    const char *extension;
    const char *uti;
} known_file_types[] = {
    {"dmg", "com.apple.disk-image-udif"},
    {"ipa", "com.apple.itunes.ipa"},
    {"ipsw", "com.apple.itunes.ipsw"},
    {"mobileprovision", "com.apple.mobileprovision"},
    {"provisionprofile", "com.apple.provisionprofile"},
};

static bool is_known_macos_uti(const char *uti) {
    for (size_t i = 0; i < sizeof(known_file_types) / sizeof(*known_file_types); ++i) {
        if (strcmp(uti, known_file_types[i].uti) == 0) {
            return true;
        }
    }
    for (size_t i = 0; i < sizeof(known_package_types) / sizeof(*known_package_types); ++i) {
        if (strcmp(uti, known_package_types[i].uti) == 0) {
            return true;
        }
    }
    return false;
}

static IMP orig_ut_type_with_identifier;

// iOS CoreTypes omits macOS-only UTIs like com.apple.itunes.ipa that guest macOS tools force-unwrap via UTType(_:).
static UTType *ut_type_with_identifier(Class self, SEL _cmd, NSString *identifier) {
    UTType *result = ((UTType * (*)(Class, SEL, NSString *)) orig_ut_type_with_identifier)(self, _cmd, identifier);
    if (result != nil || identifier == nil) {
        return result;
    }
    const char *raw = identifier.UTF8String;
    if (raw != nullptr && is_known_macos_uti(raw)) {
        SEL fallback = sel_registerName("_typeWithIdentifier:allowUndeclared:");
        if ([self respondsToSelector:fallback]) {
            return ((UTType * (*)(Class, SEL, NSString *, BOOL)) objc_msgSend)(self, fallback, identifier, YES);
        }
    }
    return nil;
}

static void install_uttype(void) {
    static _Atomic bool uttype_installed;
    if (atomic_load_explicit(&uttype_installed, memory_order_acquire)) {
        return;
    }
    Class ut = objc_lookUpClass("UTType");
    if (ut == Nil) {
        return;
    }
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        swizzle(ut, @selector(typeWithIdentifier:), (IMP)ut_type_with_identifier, &orig_ut_type_with_identifier, true);
        atomic_store_explicit(&uttype_installed, true, memory_order_release);
    });
}

static Class uttype_class(void) {
    Class cls = objc_lookUpClass("UTType");
    if (cls == Nil) {
        darwin_host_dlopen("/System/Library/Frameworks/UniformTypeIdentifiers.framework/UniformTypeIdentifiers",
                           RTLD_LAZY);
        cls = objc_lookUpClass("UTType");
    }
    if (cls != Nil) {
        install_uttype();
    }
    return cls;
}

static NSString *package_type_for_name(const char *name) {
    const char *dot = strrchr(name, '.');
    if (dot == nullptr || dot == name || dot[1] == '\0') {
        return nil;
    }
    const char *ext = dot + 1;
    NSString *ext_str = ns_string(ext);
    if (ext_str != nil) {
        NSDictionary *registered =
            objc_getAssociatedObject(fc.NSURL, sel_registerName("swiptermRegisteredPackageTypes"));
        NSString *custom = registered[ext_str.lowercaseString];
        if (custom != nil) {
            return custom;
        }
    }
    for (size_t i = 0; i < sizeof(known_package_types) / sizeof(*known_package_types); ++i) {
        if (strcasecmp(ext, known_package_types[i].extension) == 0) {
            return ns_string(known_package_types[i].uti);
        }
    }
    Class ut = uttype_class();
    if (ut != Nil && ext_str != nil) {
        UTType *pkg = [ut typeWithIdentifier:ns_string("com.apple.package")];
        if (pkg != nil) {
            UTType *type = [ut typeWithFilenameExtension:ext_str conformingToType:pkg];
            if (type != nil && !type.isDynamic) {
                return type.identifier;
            }
        }
    }
    return nil;
}

static NSString *file_type_for_name(const char *name) {
    const char *dot = strrchr(name, '.');
    if (dot == nullptr || dot == name) {
        return nil;
    }
    for (size_t i = 0; i < sizeof(known_file_types) / sizeof(*known_file_types); ++i) {
        if (strcasecmp(dot + 1, known_file_types[i].extension) == 0) {
            return ns_string(known_file_types[i].uti);
        }
    }
    return nil;
}

// Whether the host knows nothing better than that there is some file or directory.
static bool is_vague_type(NSString *identifier, bool directory) {
    const char *raw = identifier.UTF8String;
    return raw == nullptr || strncmp(raw, "dyn.", 4) == 0 ||
           (directory && (strcmp(raw, "public.folder") == 0 || strcmp(raw, "public.directory") == 0 ||
                          strcmp(raw, "com.apple.package") == 0));
}

static id remap_type_value(NSURL *url, NSString *key, id value) {
    bool is_identifier = key_equals(key, fc.NSURLTypeIdentifierKey);
    bool is_content = key_equals(key, fc.NSURLContentTypeKey);
    bool is_package = key_equals(key, fc.NSURLIsPackageKey);
    if (!(is_identifier || is_content || is_package) || !vfs_ready() || !url.isFileURL) {
        return value;
    }
    char path[PATH_MAX];
    struct stat info;
    if (![url getFileSystemRepresentation:path maxLength:sizeof(path)] || (lstat)(path, &info) != 0 ||
        !(S_ISREG(info.st_mode) || S_ISDIR(info.st_mode))) {
        return value;
    }
    char scratch[DARWIN_PATH_MAX];
    const char *name = base_name(path, scratch);
    bool directory = S_ISDIR(info.st_mode);
    if (is_package) {
        return directory && ![(NSNumber *)value boolValue] && package_type_for_name(name) != nil
                   ? [fc.NSNumber numberWithBool:YES]
                   : value;
    }
    if (!is_vague_type(is_identifier ? (NSString *)value : [(UTType *)value identifier], directory)) {
        return value;
    }
    NSString *known = directory ? package_type_for_name(name) : file_type_for_name(name);
    if (known == nil) {
        return value;
    }
    return is_identifier ? known : [uttype_class() typeWithIdentifier:known] ?: value;
}

static IMP orig_url_get_resource;

static BOOL url_get_resource(NSURL *self, SEL _cmd, id __autoreleasing *value, NSString *key,
                             NSError *__autoreleasing *error) {
    BOOL found = ((BOOL (*)(id, SEL, id __autoreleasing *, NSString *,
                            NSError *__autoreleasing *))orig_url_get_resource)(self, _cmd, value, key, error);
    if (found && value != nullptr) {
        *value = remap_type_value(self, key, *value);
    }
    return found;
}

static IMP orig_url_resource_values;

static NSDictionary *url_resource_values(NSURL *self, SEL _cmd, NSArray *keys, NSError *__autoreleasing *error) {
    NSDictionary *values = ((NSDictionary * (*)(id, SEL, NSArray *, NSError * __autoreleasing *))
                                orig_url_resource_values)(self, _cmd, keys, error);
    if (values == nil) {
        return nil;
    }
    NSMutableDictionary *mapped = nil;
    for (NSString *key in keys) {
        id value = values[key];
        id replacement = remap_type_value(self, key, value);
        if (replacement != value) {
            mapped = mapped ?: [values mutableCopy];
            mapped[key] = replacement;
        }
    }
    return mapped ?: values;
}

// MARK: - Owners

static IMP orig_fm_attrs;

static NSDictionary *fm_attrs(NSFileManager *self, SEL _cmd, NSString *path, NSError *__autoreleasing *error) {
    NSDictionary *attributes =
        ((NSDictionary * (*)(id, SEL, NSString *, NSError * __autoreleasing *)) orig_fm_attrs)(self, _cmd, path, error);
    char buffer[PATH_MAX];
    if (attributes == nil || alias_from_path(path, buffer) == nullptr) {
        return attributes;
    }
    uid_t uid = [(NSNumber *)attributes[fc.NSFileOwnerAccountID] unsignedIntValue];
    gid_t gid = [(NSNumber *)attributes[fc.NSFileGroupOwnerAccountID] unsignedIntValue];
    const struct darwin_directory *directory = darwin_directory_lock(&darwin_runtime);
    const user_entry *user = darwin_user_by_uid(directory, uid);
    const group_entry *group = darwin_group_by_gid(directory, gid);
    NSString *owner_name = user != nullptr ? ns_string(user->name) : nil;
    NSString *group_name = group != nullptr ? ns_string(group->name) : nil;
    darwin_directory_unlock(&darwin_runtime);
    NSMutableDictionary *mapped = [attributes mutableCopy];
    mapped[fc.NSFileOwnerAccountName] = owner_name;
    mapped[fc.NSFileGroupOwnerAccountName] = group_name;
    return mapped;
}

static IMP orig_fm_set_attrs;

static BOOL fm_set_attrs(NSFileManager *self, SEL _cmd, NSDictionary *attributes, NSString *path,
                         NSError *__autoreleasing *error) {
    NSString *owner_name = attributes[fc.NSFileOwnerAccountName];
    NSString *group_name = attributes[fc.NSFileGroupOwnerAccountName];
    char buffer[PATH_MAX];
    if ((owner_name != nil || group_name != nil) && alias_from_path(path, buffer) != nullptr) {
        NSMutableDictionary *mapped = [attributes mutableCopy];
        mapped[fc.NSFileOwnerAccountName] = nil;
        mapped[fc.NSFileGroupOwnerAccountName] = nil;
        const struct darwin_directory *directory = darwin_directory_lock(&darwin_runtime);
        const user_entry *user = owner_name != nil ? darwin_user_by_name(directory, owner_name.UTF8String) : nullptr;
        const group_entry *group = group_name != nil ? darwin_group_by_name(directory, group_name.UTF8String) : nullptr;
        NSNumber *uid = user != nullptr ? [fc.NSNumber numberWithUnsignedInt:user->uid] : nil;
        NSNumber *gid = group != nullptr ? [fc.NSNumber numberWithUnsignedInt:group->gid] : nil;
        darwin_directory_unlock(&darwin_runtime);
        mapped[fc.NSFileOwnerAccountID] = attributes[fc.NSFileOwnerAccountID] ?: uid;
        mapped[fc.NSFileGroupOwnerAccountID] = attributes[fc.NSFileGroupOwnerAccountID] ?: gid;
        attributes = mapped;
    }
    return ((BOOL (*)(id, SEL, NSDictionary *, NSString *, NSError *__autoreleasing *))orig_fm_set_attrs)(
        self, _cmd, attributes, path, error);
}

// MARK: - Symbolic links

static IMP orig_pathstore_resolve_symlinks;

static NSString *pathstore_resolve_symlinks(NSString *self, SEL _cmd) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(self, buf);
    if (guest != nullptr) {
        char resolved[DARWIN_PATH_MAX];
        if (!resolve_symlinks_guest(guest, resolved)) {
            return self;
        }
        return alias_string_for_guest(resolved) ?: self;
    }
    if (vfs_ready() && darwin_image_containing((uintptr_t)__builtin_return_address(0)) != nullptr && self.length > 0 &&
        [self getFileSystemRepresentation:buf maxLength:sizeof(buf)] && buf[0] == '/') {
        char resolved[DARWIN_PATH_MAX];
        if (resolve_symlinks_guest(buf, resolved)) {
            return ns_string(resolved) ?: self;
        }
    }
    return ((NSString * (*)(id, SEL)) orig_pathstore_resolve_symlinks)(self, _cmd);
}

// MARK: - Bookmarks and security scopes

static const uint8_t swipterm_bookmark_magic[8] = {'S', 'W', 'P', 'T', 'B', 'M', 'K', '1'};

enum : uint32_t {
    BOOKMARK_VERSION = 1,
    BOOKMARK_FLAG_IS_DIR = 1u << 0,
    BOOKMARK_FLAG_HAS_RELATIVE = 1u << 1,
};

typedef struct __attribute__((packed)) {
    uint8_t magic[8];
    uint32_t version;
    uint32_t flags;
    uint32_t dev;
    uint64_t ino;
    uint32_t path_len;
    uint32_t rel_len;
    uint32_t props_len;
} swipterm_bookmark_header;

static bool is_synthetic_bookmark(NSData *data) {
    return data != nil && data.length >= sizeof(swipterm_bookmark_header) &&
           memcmp(data.bytes, swipterm_bookmark_magic, sizeof(swipterm_bookmark_magic)) == 0;
}

static bool parse_synthetic_bookmark(NSData *data, swipterm_bookmark_header *hdr_out, char guest[DARWIN_PATH_MAX],
                                     char rel[DARWIN_PATH_MAX], NSData *__autoreleasing *props_out) {
    if (!is_synthetic_bookmark(data)) {
        return false;
    }
    const uint8_t *bytes = data.bytes;
    swipterm_bookmark_header hdr;
    memcpy(&hdr, bytes, sizeof(hdr));
    if (hdr.version != BOOKMARK_VERSION || hdr.path_len == 0 || hdr.path_len >= DARWIN_PATH_MAX ||
        hdr.rel_len >= DARWIN_PATH_MAX) {
        return false;
    }
    uint64_t total = (uint64_t)sizeof(hdr) + hdr.path_len + hdr.rel_len + hdr.props_len;
    if (total != data.length) {
        return false;
    }
    const uint8_t *cursor = bytes + sizeof(hdr);
    memcpy(guest, cursor, hdr.path_len);
    guest[hdr.path_len] = '\0';
    cursor += hdr.path_len;
    if (hdr.rel_len > 0) {
        memcpy(rel, cursor, hdr.rel_len);
        rel[hdr.rel_len] = '\0';
        cursor += hdr.rel_len;
    } else {
        rel[0] = '\0';
    }
    if (props_out != nullptr) {
        *props_out = hdr.props_len > 0 ? [fc.NSData dataWithBytes:cursor length:hdr.props_len] : nil;
    }
    *hdr_out = hdr;
    return true;
}

static void strip_trailing_slashes(char *path) {
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') {
        path[--len] = '\0';
    }
}

static bool compute_relative_guest(const char *base_dir, const char *target, char out[DARWIN_PATH_MAX]) {
    char b[DARWIN_PATH_MAX], t[DARWIN_PATH_MAX];
    if (strlcpy(b, base_dir, sizeof(b)) >= sizeof(b) || strlcpy(t, target, sizeof(t)) >= sizeof(t)) {
        return false;
    }
    strip_trailing_slashes(b);
    strip_trailing_slashes(t);
    size_t common = 0;
    for (size_t i = 0; b[i] != '\0' && b[i] == t[i]; ++i) {
        if (b[i] == '/') {
            common = i;
        }
        if ((b[i + 1] == '\0' || b[i + 1] == '/') && (t[i + 1] == '\0' || t[i + 1] == '/')) {
            common = i + 1;
        }
    }
    const char *b_rest = b + common;
    const char *t_rest = t + common;
    while (*b_rest == '/') {
        ++b_rest;
    }
    while (*t_rest == '/') {
        ++t_rest;
    }
    out[0] = '\0';
    if (*b_rest == '\0' && *t_rest == '\0') {
        strlcpy(out, ".", DARWIN_PATH_MAX);
        return true;
    }
    while (*b_rest != '\0') {
        if (strlcat(out, out[0] == '\0' ? ".." : "/..", DARWIN_PATH_MAX) >= DARWIN_PATH_MAX) {
            return false;
        }
        const char *slash = strchr(b_rest, '/');
        if (slash == nullptr) {
            break;
        }
        b_rest = slash + 1;
        while (*b_rest == '/') {
            ++b_rest;
        }
    }
    if (*t_rest != '\0') {
        if (out[0] != '\0' && strlcat(out, "/", DARWIN_PATH_MAX) >= DARWIN_PATH_MAX) {
            return false;
        }
        if (strlcat(out, t_rest, DARWIN_PATH_MAX) >= DARWIN_PATH_MAX) {
            return false;
        }
    }
    return true;
}

static bool resolve_relative_guest(const char *base_dir, const char *rel, char out[DARWIN_PATH_MAX]) {
    char combined[DARWIN_PATH_MAX];
    if (rel[0] == '/') {
        if (strlcpy(combined, rel, sizeof(combined)) >= sizeof(combined)) {
            return false;
        }
    } else if (!join_path(base_dir, rel, combined)) {
        return false;
    }
    const char *parts[DARWIN_PATH_MAX / 2];
    size_t lengths[DARWIN_PATH_MAX / 2];
    size_t count = 0;
    for (const char *p = combined; *p != '\0';) {
        while (*p == '/') {
            ++p;
        }
        if (*p == '\0') {
            break;
        }
        const char *end = strchr(p, '/');
        size_t len = end != nullptr ? (size_t)(end - p) : strlen(p);
        if (len == 1 && p[0] == '.') {
        } else if (len == 2 && p[0] == '.' && p[1] == '.') {
            if (count > 0) {
                --count;
            }
        } else if (count < sizeof(parts) / sizeof(*parts)) {
            parts[count] = p;
            lengths[count] = len;
            ++count;
        }
        p += len;
    }
    if (count == 0) {
        strlcpy(out, "/", DARWIN_PATH_MAX);
        return true;
    }
    size_t pos = 0;
    for (size_t i = 0; i < count; ++i) {
        if (pos + 1 + lengths[i] >= DARWIN_PATH_MAX) {
            return false;
        }
        out[pos++] = '/';
        memcpy(out + pos, parts[i], lengths[i]);
        pos += lengths[i];
    }
    out[pos] = '\0';
    return true;
}

static bool bookmark_guest_path(NSURL *url, char guest[DARWIN_PATH_MAX]) {
    char host[PATH_MAX];
    if (!vfs_ready() || !url.isFileURL || ![url getFileSystemRepresentation:host maxLength:sizeof(host)] ||
        host[0] != '/') {
        guest[0] = '\0';
        return false;
    }
    return darwin_path_to_guest(host, guest);
}

static bool relative_guest_dir(NSURL *url, char dir[DARWIN_PATH_MAX]) {
    char base[DARWIN_PATH_MAX];
    struct stat st;
    if (!bookmark_guest_path(url, base) && (base[0] != '/' || shim_lstat(base, &st) != 0)) {
        return false;
    }
    if (shim_stat(base, &st) == 0 && !S_ISDIR(st.st_mode)) {
        return parent_path(base, dir);
    }
    return strlcpy(dir, base, DARWIN_PATH_MAX) < DARWIN_PATH_MAX;
}

static NSData *create_synthetic_bookmark(NSURL *url, char guest[DARWIN_PATH_MAX], const struct stat *lst, NSArray *keys,
                                         NSURL *relativeURL) {
    strip_trailing_slashes(guest);
    char base_dir[DARWIN_PATH_MAX], rel_guest[DARWIN_PATH_MAX];
    bool has_rel = relativeURL != nil && relative_guest_dir(relativeURL, base_dir) &&
                   compute_relative_guest(base_dir, guest, rel_guest);

    NSData *props_data = nil;
    if (keys != nil && keys.count > 0) {
        NSMutableDictionary *props = [fc.NSMutableDictionary dictionary];
        NSURL *source = alias_url_for_guest(guest, S_ISDIR(lst->st_mode));
        for (NSString *key in keys) {
            if (key_equals(key, fc.NSURLPathKey)) {
                continue;
            }
            if (key_equals(key, fc.NSURLCanonicalPathKey)) {
                char canonical[DARWIN_PATH_MAX];
                props[key] = ns_string(resolve_symlinks_guest(guest, canonical) ? canonical : guest);
                continue;
            }
            id val = nil;
            if ([source getResourceValue:&val forKey:key error:nil] && val != nil &&
                [fc.NSPropertyListSerialization propertyList:val isValidForFormat:NSPropertyListBinaryFormat_v1_0]) {
                props[key] = val;
            }
        }
        if (props.count > 0) {
            props_data = [fc.NSPropertyListSerialization dataWithPropertyList:props
                                                                       format:NSPropertyListBinaryFormat_v1_0
                                                                      options:0
                                                                        error:nil];
        }
    }

    bool is_dir = S_ISDIR(lst->st_mode) || (S_ISLNK(lst->st_mode) && url.hasDirectoryPath);
    swipterm_bookmark_header hdr = {
        .version = BOOKMARK_VERSION,
        .flags = (is_dir ? BOOKMARK_FLAG_IS_DIR : 0) | (has_rel ? BOOKMARK_FLAG_HAS_RELATIVE : 0),
        .dev = (uint32_t)lst->st_dev,
        .ino = (uint64_t)lst->st_ino,
        .path_len = (uint32_t)strlen(guest),
        .rel_len = has_rel ? (uint32_t)strlen(rel_guest) : 0,
        .props_len = (uint32_t)props_data.length,
    };
    memcpy(hdr.magic, swipterm_bookmark_magic, sizeof(hdr.magic));

    NSMutableData *out = [fc.NSMutableData dataWithCapacity:sizeof(hdr) + hdr.path_len + hdr.rel_len + hdr.props_len];
    [out appendBytes:&hdr length:sizeof(hdr)];
    [out appendBytes:guest length:hdr.path_len];
    if (hdr.rel_len > 0) {
        [out appendBytes:rel_guest length:hdr.rel_len];
    }
    if (hdr.props_len > 0) {
        [out appendData:props_data];
    }
    return out;
}

static IMP orig_url_bookmark_data;

static NSData *url_bookmark_data(NSURL *self, SEL _cmd, NSURLBookmarkCreationOptions options, NSArray *keys,
                                 NSURL *relativeURL, NSError *__autoreleasing *error) {
    char guest[DARWIN_PATH_MAX];
    struct stat lst;
    if (bookmark_guest_path(self, guest)) {
        if (shim_lstat(guest, &lst) != 0) {
            set_error(error, errno, self.path);
            return nil;
        }
    } else {
        NSError *orig_err = nil;
        NSData *data =
            ((NSData * (*)(id, SEL, NSURLBookmarkCreationOptions, NSArray *, NSURL *, NSError * __autoreleasing *))
                 orig_url_bookmark_data)(self, _cmd, options, keys, relativeURL,
                                         error != nullptr ? &orig_err : nullptr);
        if (data != nil) {
            return data;
        }
        if (guest[0] != '/' || shim_lstat(guest, &lst) != 0) {
            if (error != nullptr) {
                *error = orig_err;
            }
            return nil;
        }
    }
    return create_synthetic_bookmark(self, guest, &lst, keys, relativeURL);
}

typedef id __attribute__((ns_returns_retained)) (*url_init_bookmark_imp)(id __attribute__((ns_consumed)), SEL, NSData *,
                                                                         NSURLBookmarkResolutionOptions, NSURL *,
                                                                         BOOL *, NSError *__autoreleasing *);
static url_init_bookmark_imp orig_url_init_resolving_bookmark;

static id __attribute__((ns_returns_retained)) url_init_resolving_bookmark(id __attribute__((ns_consumed)) self,
                                                                           SEL _cmd, NSData *bookmarkData,
                                                                           NSURLBookmarkResolutionOptions options,
                                                                           NSURL *relativeURL, BOOL *isStale,
                                                                           NSError *__autoreleasing *error) {
    if (!vfs_ready() || !is_synthetic_bookmark(bookmarkData)) {
        return orig_url_init_resolving_bookmark(self, _cmd, bookmarkData, options, relativeURL, isStale, error);
    }
    swipterm_bookmark_header hdr;
    char stored_guest[DARWIN_PATH_MAX], stored_rel[DARWIN_PATH_MAX];
    if (!parse_synthetic_bookmark(bookmarkData, &hdr, stored_guest, stored_rel, nullptr)) {
        if (isStale != nullptr) {
            *isStale = NO;
        }
        set_cocoa_error(error, NSFileReadCorruptFileError, nil, nil);
        return nil;
    }

    char resolved_guest[DARWIN_PATH_MAX];
    strlcpy(resolved_guest, stored_guest, sizeof(resolved_guest));
    struct stat st;
    bool found = false;
    bool stale = false;

    if ((hdr.flags & BOOKMARK_FLAG_HAS_RELATIVE) != 0 && relativeURL != nil && stored_rel[0] != '\0') {
        char base_dir[DARWIN_PATH_MAX], candidate[DARWIN_PATH_MAX];
        if (relative_guest_dir(relativeURL, base_dir) && resolve_relative_guest(base_dir, stored_rel, candidate) &&
            shim_lstat(candidate, &st) == 0) {
            strlcpy(resolved_guest, candidate, sizeof(resolved_guest));
            found = true;
        }
    }
    if (!found && shim_lstat(resolved_guest, &st) == 0) {
        found = true;
    }
    if (!found && hdr.dev != 0 && hdr.ino != 0) {
        fsid_t fsid = {.val = {(int32_t)hdr.dev, 0}};
        char moved[DARWIN_PATH_MAX];
        if (shim_fsgetpath(moved, sizeof(moved), &fsid, hdr.ino) > 0 && shim_lstat(moved, &st) == 0) {
            strlcpy(resolved_guest, moved, sizeof(resolved_guest));
            found = true;
            stale = true;
        }
    }
    if (!found) {
        if (isStale != nullptr) {
            *isStale = NO;
        }
        set_error(error, ENOENT, alias_string_for_guest(resolved_guest));
        return nil;
    }
    if (isStale != nullptr) {
        *isStale = stale ? YES : NO;
    }
    bool is_dir = S_ISDIR(st.st_mode) || (S_ISLNK(st.st_mode) && (hdr.flags & BOOKMARK_FLAG_IS_DIR) != 0);
    char host[PATH_MAX];
    if (!darwin_guest_path_alias(resolved_guest, host)) {
        set_error(error, ENAMETOOLONG, nil);
        return nil;
    }
    return [(NSURL *)self initFileURLWithFileSystemRepresentation:host isDirectory:is_dir relativeToURL:nil];
}

static IMP orig_url_by_resolving_bookmark;

static NSURL *url_by_resolving_bookmark(Class self, SEL _cmd, NSData *bookmarkData,
                                        NSURLBookmarkResolutionOptions options, NSURL *relativeURL, BOOL *isStale,
                                        NSError *__autoreleasing *error) {
    if (!vfs_ready() || !is_synthetic_bookmark(bookmarkData)) {
        return ((NSURL * (*)(Class, SEL, NSData *, NSURLBookmarkResolutionOptions, NSURL *, BOOL *,
                             NSError * __autoreleasing *))
                    orig_url_by_resolving_bookmark)(self, _cmd, bookmarkData, options, relativeURL, isStale, error);
    }
    return [[self alloc] initByResolvingBookmarkData:bookmarkData
                                             options:options
                                       relativeToURL:relativeURL
                                 bookmarkDataIsStale:isStale
                                               error:error];
}

static IMP orig_url_values_from_bookmark;

static NSDictionary *url_values_from_bookmark(Class self, SEL _cmd, NSArray *keys, NSData *bookmarkData) {
    if (!vfs_ready() || !is_synthetic_bookmark(bookmarkData)) {
        return ((NSDictionary * (*)(Class, SEL, NSArray *, NSData *)) orig_url_values_from_bookmark)(self, _cmd, keys,
                                                                                                     bookmarkData);
    }
    swipterm_bookmark_header hdr;
    char stored_guest[DARWIN_PATH_MAX], stored_rel[DARWIN_PATH_MAX];
    NSData *props_data = nil;
    if (!parse_synthetic_bookmark(bookmarkData, &hdr, stored_guest, stored_rel, &props_data)) {
        return nil;
    }
    NSDictionary *saved = nil;
    if (props_data != nil) {
        id decoded = [fc.NSPropertyListSerialization propertyListWithData:props_data
                                                                  options:NSPropertyListImmutable
                                                                   format:nullptr
                                                                    error:nil];
        if ([decoded isKindOfClass:fc.NSDictionary]) {
            saved = decoded;
        }
    }
    NSMutableDictionary *result = [fc.NSMutableDictionary dictionary];
    char scratch[DARWIN_PATH_MAX];
    bool is_dir = (hdr.flags & BOOKMARK_FLAG_IS_DIR) != 0;
    for (NSString *key in keys) {
        id val = saved != nil ? saved[key] : nil;
        if (key_equals(key, fc.NSURLPathKey)) {
            val = alias_string_for_guest(stored_guest);
        } else if (key_equals(key, fc.NSURLCanonicalPathKey) && [val isKindOfClass:fc.NSString]) {
            val = alias_string_for_guest([val UTF8String]);
        } else if (val == nil) {
            if (key_equals(key, fc.NSURLNameKey) || key_equals(key, fc.NSURLLocalizedNameKey)) {
                val = ns_string(base_name(stored_guest, scratch));
            } else if (key_equals(key, fc.NSURLIsDirectoryKey)) {
                val = [fc.NSNumber numberWithBool:is_dir ? YES : NO];
            } else if (key_equals(key, fc.NSURLIsRegularFileKey)) {
                val = [fc.NSNumber numberWithBool:is_dir ? NO : YES];
            }
        }
        if (val != nil) {
            result[key] = val;
        }
    }
    return result;
}

static IMP orig_url_write_bookmark;

static BOOL url_write_bookmark(Class self, SEL _cmd, NSData *bookmarkData, NSURL *bookmarkFileURL,
                               NSURLBookmarkFileCreationOptions options, NSError *__autoreleasing *error) {
    if (is_synthetic_bookmark(bookmarkData)) {
        return [bookmarkData writeToURL:bookmarkFileURL options:NSDataWritingAtomic error:error];
    }
    return ((BOOL (*)(Class, SEL, NSData *, NSURL *, NSURLBookmarkFileCreationOptions,
                      NSError *__autoreleasing *))orig_url_write_bookmark)(self, _cmd, bookmarkData, bookmarkFileURL,
                                                                           options, error);
}

static IMP orig_url_bookmark_contents;

static NSData *url_bookmark_contents(Class self, SEL _cmd, NSURL *bookmarkFileURL, NSError *__autoreleasing *error) {
    NSData *data = [fc.NSData dataWithContentsOfURL:bookmarkFileURL options:0 error:nil];
    if (is_synthetic_bookmark(data)) {
        return data;
    }
    return ((NSData * (*)(Class, SEL, NSURL *, NSError * __autoreleasing *))
                orig_url_bookmark_contents)(self, _cmd, bookmarkFileURL, error);
}

static IMP orig_url_start_accessing;

static BOOL url_start_accessing(NSURL *self, SEL _cmd) {
    char buf[PATH_MAX];
    if (alias_from_url(self, buf) != nullptr) {
        return YES;
    }
    return ((BOOL (*)(id, SEL))orig_url_start_accessing)(self, _cmd);
}

static IMP orig_url_stop_accessing;

static void url_stop_accessing(NSURL *self, SEL _cmd) {
    char buf[PATH_MAX];
    if (alias_from_url(self, buf) != nullptr) {
        return;
    }
    ((void (*)(id, SEL))orig_url_stop_accessing)(self, _cmd);
}

// MARK: - Installation

static void load_foundation_symbols(void) {
    fc.NSData = objc_lookUpClass("NSData");
    fc.NSDictionary = objc_lookUpClass("NSDictionary");
    fc.NSError = objc_lookUpClass("NSError");
    fc.NSFileManager = objc_lookUpClass("NSFileManager");
    fc.NSMutableData = objc_lookUpClass("NSMutableData");
    fc.NSMutableDictionary = objc_lookUpClass("NSMutableDictionary");
    fc.NSNumber = objc_lookUpClass("NSNumber");
    fc.NSPropertyListSerialization = objc_lookUpClass("NSPropertyListSerialization");
    fc.NSString = objc_lookUpClass("NSString");
    fc.NSURL = objc_lookUpClass("NSURL");

#define LOAD_CONST(name) fc.name = load_constant(#name)
    LOAD_CONST(NSCocoaErrorDomain);
    LOAD_CONST(NSPOSIXErrorDomain);
    LOAD_CONST(NSUnderlyingErrorKey);
    LOAD_CONST(NSFilePathErrorKey);

    LOAD_CONST(NSFileOwnerAccountID);
    LOAD_CONST(NSFileGroupOwnerAccountID);
    LOAD_CONST(NSFileOwnerAccountName);
    LOAD_CONST(NSFileGroupOwnerAccountName);

    LOAD_CONST(NSURLNameKey);
    LOAD_CONST(NSURLLocalizedNameKey);
    LOAD_CONST(NSURLIsRegularFileKey);
    LOAD_CONST(NSURLIsDirectoryKey);
    LOAD_CONST(NSURLIsPackageKey);
    LOAD_CONST(NSURLPathKey);
    LOAD_CONST(NSURLCanonicalPathKey);
    LOAD_CONST(NSURLTypeIdentifierKey);
    LOAD_CONST(NSURLContentTypeKey);
#undef LOAD_CONST
}

static void install_all(void) {
    load_foundation_symbols();

    Class fm = fc.NSFileManager;
    swizzle(fm, @selector(attributesOfItemAtPath:error:), (IMP)fm_attrs, &orig_fm_attrs, false);
    swizzle(fm, @selector(setAttributes:ofItemAtPath:error:), (IMP)fm_set_attrs, &orig_fm_set_attrs, false);

    swizzle(objc_lookUpClass("NSPathStore2"), @selector(stringByResolvingSymlinksInPath),
            (IMP)pathstore_resolve_symlinks, &orig_pathstore_resolve_symlinks, false);

    Class url = fc.NSURL;
    swizzle(url, @selector(getResourceValue:forKey:error:), (IMP)url_get_resource, &orig_url_get_resource, false);
    swizzle(url, @selector(resourceValuesForKeys:error:), (IMP)url_resource_values, &orig_url_resource_values, false);
    swizzle(url, @selector(bookmarkDataWithOptions:includingResourceValuesForKeys:relativeToURL:error:),
            (IMP)url_bookmark_data, &orig_url_bookmark_data, false);
    swizzle(url, @selector(initByResolvingBookmarkData:options:relativeToURL:bookmarkDataIsStale:error:),
            (IMP)url_init_resolving_bookmark, (IMP *)&orig_url_init_resolving_bookmark, false);
    swizzle(url, @selector(URLByResolvingBookmarkData:options:relativeToURL:bookmarkDataIsStale:error:),
            (IMP)url_by_resolving_bookmark, &orig_url_by_resolving_bookmark, true);
    swizzle(url, @selector(resourceValuesForKeys:fromBookmarkData:), (IMP)url_values_from_bookmark,
            &orig_url_values_from_bookmark, true);
    swizzle(url, @selector(writeBookmarkData:toURL:options:error:), (IMP)url_write_bookmark, &orig_url_write_bookmark,
            true);
    swizzle(url, @selector(bookmarkDataWithContentsOfURL:error:), (IMP)url_bookmark_contents,
            &orig_url_bookmark_contents, true);
    swizzle(url, @selector(startAccessingSecurityScopedResource), (IMP)url_start_accessing, &orig_url_start_accessing,
            false);
    swizzle(url, @selector(stopAccessingSecurityScopedResource), (IMP)url_stop_accessing, &orig_url_stop_accessing,
            false);
}

void darwin_foundation_install(void) {
    install_uttype();
    static _Atomic bool installed;
    if (atomic_load_explicit(&installed, memory_order_acquire)) {
        return;
    }
    if (objc_lookUpClass("NSFileManager") == Nil) {
        return;
    }
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        install_all();
        atomic_store_explicit(&installed, true, memory_order_release);
    });
}
