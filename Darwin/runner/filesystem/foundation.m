// On iOS the dyld shared cache reaches libsystem_kernel through direct branches rather than GOT slots, so host
// Foundation file APIs bypass host_calls.c. Swizzling Foundation methods intercepts container alias paths in writable
// libobjc metadata and passes non-alias host paths through to the original implementations.
#include "runner/filesystem/foundation.h"

#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/resolve.h"
#include "runner/filesystem/vfd.h"
#include "runner/loader/host.h"
#include "runner/loader/image.h"
#include "runner/runtime.h"
#include "shared/allocation.h"
#include "shared/directory.h"

#import <Foundation/Foundation.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <copyfile.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <removefile.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

int shim_mkpath_np(const char *path, mode_t mode);
ssize_t shim_readlink(const char *path, char *buffer, size_t size);
char *shim_realpath(const char *path, char *resolved);
int shim_linkat(int fromfd, const char *from, int tofd, const char *to, int flags);
int shim_renameatx_np(int fromfd, const char *from, int tofd, const char *to, unsigned int flags);
int shim_fchownat(int dirfd, const char *path, uid_t owner, gid_t group, int flags);
int shim_utimensat(int dirfd, const char *path, const struct timespec times[2], int flags);
int shim_fchflagsat(int dirfd, const char *path, uint32_t flags, int at_flags);
int shim_setattrlist(const char *path, void *list, void *buffer, size_t size, unsigned int options);
int shim_copyfile(const char *from, const char *to, copyfile_state_t state, copyfile_flags_t flags);
int shim_removefile(const char *path, removefile_state_t state, removefile_flags_t flags);
ssize_t shim_getxattr(const char *path, const char *name, void *value, size_t size, uint32_t position, int options);

// MARK: - Runtime Foundation bindings

// Runner and worker link only -lobjc (-fno-autolink), so classes and string constants are resolved at runtime.
static struct {
    Class NSFileManager;
    Class NSData;
    Class NSMutableData;
    Class NSURL;
    Class NSString;
    Class NSMutableArray;
    Class NSDictionary;
    Class NSMutableDictionary;
    Class NSNumber;
    Class NSDate;
    Class NSError;
    Class NSFileHandle;
    Class NSPropertyListSerialization;
    Class NSDirectoryEnumerator;
    Class SwiptermDirectoryEnumerator;
    ptrdiff_t enum_state_offset;

    __unsafe_unretained NSString *NSCocoaErrorDomain;
    __unsafe_unretained NSString *NSPOSIXErrorDomain;
    __unsafe_unretained NSString *NSUnderlyingErrorKey;
    __unsafe_unretained NSString *NSFilePathErrorKey;

    __unsafe_unretained NSString *NSFileType;
    __unsafe_unretained NSString *NSFileTypeRegular;
    __unsafe_unretained NSString *NSFileTypeDirectory;
    __unsafe_unretained NSString *NSFileTypeSymbolicLink;
    __unsafe_unretained NSString *NSFileTypeSocket;
    __unsafe_unretained NSString *NSFileTypeCharacterSpecial;
    __unsafe_unretained NSString *NSFileTypeBlockSpecial;
    __unsafe_unretained NSString *NSFileTypeUnknown;
    __unsafe_unretained NSString *NSFileSize;
    __unsafe_unretained NSString *NSFileModificationDate;
    __unsafe_unretained NSString *NSFileCreationDate;
    __unsafe_unretained NSString *NSFilePosixPermissions;
    __unsafe_unretained NSString *NSFileOwnerAccountID;
    __unsafe_unretained NSString *NSFileGroupOwnerAccountID;
    __unsafe_unretained NSString *NSFileOwnerAccountName;
    __unsafe_unretained NSString *NSFileGroupOwnerAccountName;
    __unsafe_unretained NSString *NSFileReferenceCount;
    __unsafe_unretained NSString *NSFileSystemNumber;
    __unsafe_unretained NSString *NSFileSystemFileNumber;
    __unsafe_unretained NSString *NSFileImmutable;
    __unsafe_unretained NSString *NSFileAppendOnly;
    __unsafe_unretained NSString *NSFileExtensionHidden;
    __unsafe_unretained NSString *NSFileSystemSize;
    __unsafe_unretained NSString *NSFileSystemFreeSize;
    __unsafe_unretained NSString *NSFileSystemNodes;
    __unsafe_unretained NSString *NSFileSystemFreeNodes;

    __unsafe_unretained NSString *NSURLNameKey;
    __unsafe_unretained NSString *NSURLLocalizedNameKey;
    __unsafe_unretained NSString *NSURLIsRegularFileKey;
    __unsafe_unretained NSString *NSURLIsDirectoryKey;
    __unsafe_unretained NSString *NSURLIsSymbolicLinkKey;
    __unsafe_unretained NSString *NSURLIsAliasFileKey;
    __unsafe_unretained NSString *NSURLIsVolumeKey;
    __unsafe_unretained NSString *NSURLIsPackageKey;
    __unsafe_unretained NSString *NSURLIsHiddenKey;
    __unsafe_unretained NSString *NSURLHasHiddenExtensionKey;
    __unsafe_unretained NSString *NSURLIsReadableKey;
    __unsafe_unretained NSString *NSURLIsWritableKey;
    __unsafe_unretained NSString *NSURLIsExecutableKey;
    __unsafe_unretained NSString *NSURLIsUserImmutableKey;
    __unsafe_unretained NSString *NSURLIsSystemImmutableKey;
    __unsafe_unretained NSString *NSURLIsExcludedFromBackupKey;
    __unsafe_unretained NSString *NSURLFileSizeKey;
    __unsafe_unretained NSString *NSURLTotalFileSizeKey;
    __unsafe_unretained NSString *NSURLFileAllocatedSizeKey;
    __unsafe_unretained NSString *NSURLTotalFileAllocatedSizeKey;
    __unsafe_unretained NSString *NSURLCreationDateKey;
    __unsafe_unretained NSString *NSURLContentModificationDateKey;
    __unsafe_unretained NSString *NSURLContentAccessDateKey;
    __unsafe_unretained NSString *NSURLAttributeModificationDateKey;
    __unsafe_unretained NSString *NSURLLinkCountKey;
    __unsafe_unretained NSString *NSURLParentDirectoryURLKey;
    __unsafe_unretained NSString *NSURLPathKey;
    __unsafe_unretained NSString *NSURLCanonicalPathKey;
    __unsafe_unretained NSString *NSURLFileResourceTypeKey;
    __unsafe_unretained NSString *NSURLFileResourceTypeRegular;
    __unsafe_unretained NSString *NSURLFileResourceTypeDirectory;
    __unsafe_unretained NSString *NSURLFileResourceTypeSymbolicLink;
    __unsafe_unretained NSString *NSURLFileResourceTypeSocket;
    __unsafe_unretained NSString *NSURLFileResourceTypeCharacterSpecial;
    __unsafe_unretained NSString *NSURLFileResourceTypeBlockSpecial;
    __unsafe_unretained NSString *NSURLFileResourceTypeNamedPipe;
    __unsafe_unretained NSString *NSURLFileResourceTypeUnknown;
    __unsafe_unretained NSString *NSURLFileResourceIdentifierKey;
    __unsafe_unretained NSString *NSURLVolumeIdentifierKey;
    __unsafe_unretained NSString *NSURLVolumeURLKey;
    __unsafe_unretained NSString *NSURLVolumeNameKey;
    __unsafe_unretained NSString *NSURLVolumeLocalizedNameKey;
    __unsafe_unretained NSString *NSURLVolumeTotalCapacityKey;
    __unsafe_unretained NSString *NSURLVolumeAvailableCapacityKey;
    __unsafe_unretained NSString *NSURLVolumeIsReadOnlyKey;
    __unsafe_unretained NSString *NSURLVolumeIsLocalKey;
    __unsafe_unretained NSString *NSURLVolumeIsRootFileSystemKey;
    __unsafe_unretained NSString *NSURLVolumeSupportsHardLinksKey;
    __unsafe_unretained NSString *NSURLVolumeSupportsSymbolicLinksKey;
    __unsafe_unretained NSString *NSURLVolumeSupportsCaseSensitiveNamesKey;
    __unsafe_unretained NSString *NSURLVolumeSupportsCasePreservedNamesKey;
    __unsafe_unretained NSString *NSURLVolumeSupportsExtendedSecurityKey;
    __unsafe_unretained NSString *NSURLVolumeSupportsAccessPermissionsKey;
    __unsafe_unretained NSString *NSURLFileProtectionKey;
    __unsafe_unretained NSString *NSURLFileProtectionNone;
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

static NSError *make_error(int err, bool for_write, NSString *path) {
    NSInteger code = for_write ? NSFileWriteUnknownError : NSFileReadUnknownError;
    if (for_write) {
        switch (err) {
        case ENOENT:
            code = NSFileNoSuchFileError;
            break;
        case EEXIST:
            code = NSFileWriteFileExistsError;
            break;
        case EACCES:
        case EPERM:
            code = NSFileWriteNoPermissionError;
            break;
        case EROFS:
            code = NSFileWriteVolumeReadOnlyError;
            break;
        case ENOSPC:
        case EDQUOT:
            code = NSFileWriteOutOfSpaceError;
            break;
        case ENAMETOOLONG:
        case EINVAL:
            code = NSFileWriteInvalidFileNameError;
            break;
        }
    } else {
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
    }
    NSError *cause = [fc.NSError errorWithDomain:fc.NSPOSIXErrorDomain code:err userInfo:nil];
    NSMutableDictionary *info = [fc.NSMutableDictionary dictionary];
    if (fc.NSUnderlyingErrorKey != nil && cause != nil) {
        info[fc.NSUnderlyingErrorKey] = cause;
    }
    if (fc.NSFilePathErrorKey != nil && path != nil) {
        info[fc.NSFilePathErrorKey] = path;
    }
    return [fc.NSError errorWithDomain:fc.NSCocoaErrorDomain code:code userInfo:info];
}

static void set_error(NSError *__autoreleasing *error, int err, bool for_write, NSString *path) {
    if (error != nullptr) {
        *error = make_error(err, for_write, path);
    }
}

static void set_cocoa_error(NSError *__autoreleasing *error, NSInteger code, NSString *path) {
    if (error == nullptr) {
        return;
    }
    NSMutableDictionary *info = [fc.NSMutableDictionary dictionary];
    if (fc.NSFilePathErrorKey != nil && path != nil) {
        info[fc.NSFilePathErrorKey] = path;
    }
    *error = [fc.NSError errorWithDomain:fc.NSCocoaErrorDomain code:code userInfo:info];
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

static void install_uttype(void);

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

static bool is_package_name(const char *name) {
    return package_type_for_name(name) != nil;
}

static bool is_volume_root(const char *guest, const struct stat *lst) {
    if (strcmp(guest, "/") == 0) {
        return true;
    }
    char parent[DARWIN_PATH_MAX];
    struct stat pst;
    return parent_path(guest, parent) && shim_lstat(parent, &pst) == 0 && pst.st_dev != lst->st_dev;
}

static NSString *type_identifier_for_node(const char *guest, const struct stat *lst) {
    char scratch[DARWIN_PATH_MAX];
    if (S_ISLNK(lst->st_mode)) {
        return ns_string("public.symlink");
    }
    if (S_ISDIR(lst->st_mode)) {
        if (is_volume_root(guest, lst)) {
            return ns_string("public.volume");
        }
        NSString *pkg = package_type_for_name(base_name(guest, scratch));
        return pkg != nil ? pkg : ns_string("public.folder");
    }
    if (S_ISREG(lst->st_mode)) {
        const char *name = base_name(guest, scratch);
        const char *dot = strrchr(name, '.');
        if (dot != nullptr && dot != name && dot[1] != '\0') {
            const char *ext = dot + 1;
            for (size_t i = 0; i < sizeof(known_file_types) / sizeof(*known_file_types); ++i) {
                if (strcasecmp(ext, known_file_types[i].extension) == 0) {
                    return ns_string(known_file_types[i].uti);
                }
            }
            Class ut = uttype_class();
            NSString *ext_str = ns_string(ext);
            if (ut != Nil && ext_str != nil) {
                UTType *type = [ut typeWithFilenameExtension:ext_str];
                if (type != nil) {
                    return type.identifier;
                }
            }
        }
        return ns_string("public.data");
    }
    return ns_string("public.item");
}

static UTType *content_type_for_node(const char *guest, const struct stat *lst) {
    Class ut = uttype_class();
    NSString *uti = type_identifier_for_node(guest, lst);
    if (ut == Nil || uti == nil) {
        return nil;
    }
    UTType *type = [ut typeWithIdentifier:uti];
    if (type != nil) {
        return type;
    }
    if (S_ISREG(lst->st_mode)) {
        char scratch[DARWIN_PATH_MAX];
        const char *name = base_name(guest, scratch);
        const char *dot = strrchr(name, '.');
        if (dot != nullptr && dot != name && dot[1] != '\0') {
            type = [ut typeWithFilenameExtension:ns_string(dot + 1)];
            if (type != nil) {
                return type;
            }
        }
        return [ut typeWithIdentifier:ns_string("public.data")];
    }
    if (S_ISDIR(lst->st_mode)) {
        return [ut typeWithIdentifier:ns_string("public.folder")];
    }
    return [ut typeWithIdentifier:ns_string("public.item")];
}

static bool key_equals(NSString *a, NSString *b) {
    return a != nil && b != nil && (a == b || [a isEqualToString:b]);
}

// MARK: - VFS I/O & attribute helpers

static bool write_all_vfd(int fd, const void *bytes, size_t length) {
    const uint8_t *cursor = bytes;
    size_t done = 0;
    while (done < length) {
        ssize_t n = darwin_fd_write(fd, cursor + done, length - done);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        done += (size_t)n;
    }
    return true;
}

static bool write_nsdata_to_vfd(int fd, NSData *data) {
    if (data == nil || data.length == 0) {
        return true;
    }
    __block bool ok = true;
    __block int saved_err = 0;
    [data enumerateByteRangesUsingBlock:^(const void *bytes, NSRange byteRange, BOOL *stop) {
        if (!write_all_vfd(fd, bytes, byteRange.length)) {
            saved_err = errno;
            ok = false;
            *stop = YES;
        }
    }];
    if (!ok) {
        errno = saved_err;
    }
    return ok;
}

static uint8_t *read_guest_bytes(const char *guest, size_t max_length, size_t *length_out) {
    int fd = shim_open(guest, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) {
        return nullptr;
    }
    struct stat st;
    if (shim_fstat(fd, &st) != 0) {
        darwin_close_keep_errno(fd);
        return nullptr;
    }
    if (S_ISDIR(st.st_mode)) {
        shim_close(fd);
        errno = EISDIR;
        return nullptr;
    }
    size_t cap = st.st_size > 0 ? (size_t)st.st_size : 4096;
    if (max_length != NSUIntegerMax && cap > max_length) {
        cap = max_length;
    }
    if (cap == 0) {
        cap = 1;
    }
    uint8_t *buf = guest_malloc(cap);
    if (buf == nullptr) {
        shim_close(fd);
        errno = ENOMEM;
        return nullptr;
    }
    size_t total = 0;
    for (;;) {
        if (max_length != NSUIntegerMax && total >= max_length) {
            break;
        }
        if (total == cap) {
            size_t next = cap < (1 << 20) ? cap * 2 : cap + (1 << 20);
            if (max_length != NSUIntegerMax && next > max_length) {
                next = max_length;
            }
            uint8_t *grown = guest_realloc(buf, next);
            if (grown == nullptr) {
                guest_free(buf);
                shim_close(fd);
                errno = ENOMEM;
                return nullptr;
            }
            buf = grown;
            cap = next;
        }
        size_t want = cap - total;
        if (max_length != NSUIntegerMax && want > max_length - total) {
            want = max_length - total;
        }
        ssize_t n = darwin_fd_read(fd, buf + total, want);
        if (n == 0) {
            break;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            int saved = errno;
            guest_free(buf);
            shim_close(fd);
            errno = saved;
            return nullptr;
        }
        total += (size_t)n;
    }
    shim_close(fd);
    *length_out = total;
    return buf;
}

static bool write_data_to_guest(NSData *data, const char *guest, NSDataWritingOptions options,
                                NSError *__autoreleasing *error, NSString *display_path) {
    bool atomic = (options & NSDataWritingAtomic) != 0;
    bool no_overwrite = (options & NSDataWritingWithoutOverwriting) != 0;
    struct stat existing;
    bool has_existing = shim_lstat(guest, &existing) == 0;
    if (no_overwrite && has_existing) {
        set_error(error, EEXIST, true, display_path);
        return false;
    }
    if (!atomic) {
        int flags = O_WRONLY | O_CREAT | O_CLOEXEC | (no_overwrite ? O_EXCL : O_TRUNC);
        int fd = shim_open(guest, flags, 0666);
        if (fd < 0) {
            set_error(error, errno, true, display_path);
            return false;
        }
        bool ok = write_nsdata_to_vfd(fd, data);
        int saved = errno;
        if (shim_close(fd) != 0 && ok) {
            saved = errno;
            ok = false;
        }
        if (!ok) {
            set_error(error, saved, true, display_path);
        }
        return ok;
    }

    char parent[DARWIN_PATH_MAX];
    if (!parent_path(guest, parent)) {
        set_error(error, errno, true, display_path);
        return false;
    }
    char temp[DARWIN_PATH_MAX];
    int fd = -1;
    for (int attempt = 0; attempt < 32; ++attempt) {
        char name[64];
        snprintf(name, sizeof(name), ".dat.nosync%08x.%08x", arc4random(), arc4random());
        if (!join_path(parent, name, temp)) {
            set_error(error, errno, true, display_path);
            return false;
        }
        fd = shim_open(temp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
        if (fd >= 0 || errno != EEXIST) {
            break;
        }
    }
    if (fd < 0) {
        set_error(error, errno, true, display_path);
        return false;
    }
    bool ok = write_nsdata_to_vfd(fd, data);
    int saved = errno;
    if (shim_close(fd) != 0 && ok) {
        saved = errno;
        ok = false;
    }
    if (ok && has_existing && S_ISREG(existing.st_mode)) {
        shim_fchmodat(AT_FDCWD, temp, existing.st_mode & 07777, AT_SYMLINK_NOFOLLOW);
    }
    if (ok && shim_renameatx_np(AT_FDCWD, temp, AT_FDCWD, guest, no_overwrite ? RENAME_EXCL : 0) != 0) {
        saved = errno;
        ok = false;
    }
    if (!ok) {
        shim_unlink(temp);
        set_error(error, saved, true, display_path);
    }
    return ok;
}

static NSDate *date_from_timespec(struct timespec ts) {
    double seconds = (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
    return [fc.NSDate dateWithTimeIntervalSince1970:seconds];
}

static struct timespec timespec_from_date(NSDate *date) {
    double interval = date.timeIntervalSince1970;
    time_t sec = (time_t)interval;
    double frac = interval - (double)sec;
    if (frac < 0) {
        sec -= 1;
        frac += 1.0;
    }
    long nsec = (long)(frac * 1e9);
    if (nsec < 0) {
        nsec = 0;
    } else if (nsec >= 1000000000L) {
        nsec = 999999999L;
    }
    return (struct timespec){.tv_sec = sec, .tv_nsec = nsec};
}

static NSDictionary *attributes_from_stat(const struct stat *st) {
    NSMutableDictionary *dict = [fc.NSMutableDictionary dictionary];
    NSString *type = fc.NSFileTypeUnknown;
    switch (st->st_mode & S_IFMT) {
    case S_IFREG:
        type = fc.NSFileTypeRegular;
        break;
    case S_IFDIR:
        type = fc.NSFileTypeDirectory;
        break;
    case S_IFLNK:
        type = fc.NSFileTypeSymbolicLink;
        break;
    case S_IFSOCK:
        type = fc.NSFileTypeSocket;
        break;
    case S_IFCHR:
        type = fc.NSFileTypeCharacterSpecial;
        break;
    case S_IFBLK:
        type = fc.NSFileTypeBlockSpecial;
        break;
    }
    if (fc.NSFileType != nil && type != nil) {
        dict[fc.NSFileType] = type;
    }
    if (fc.NSFileSize != nil) {
        dict[fc.NSFileSize] = [fc.NSNumber numberWithUnsignedLongLong:(unsigned long long)st->st_size];
    }
    if (fc.NSFilePosixPermissions != nil) {
        dict[fc.NSFilePosixPermissions] = [fc.NSNumber numberWithUnsignedLong:(unsigned long)(st->st_mode & 07777)];
    }
    if (fc.NSFileReferenceCount != nil) {
        dict[fc.NSFileReferenceCount] = [fc.NSNumber numberWithUnsignedLong:(unsigned long)st->st_nlink];
    }
    if (fc.NSFileSystemNumber != nil) {
        dict[fc.NSFileSystemNumber] = [fc.NSNumber numberWithLong:(long)st->st_dev];
    }
    if (fc.NSFileSystemFileNumber != nil) {
        dict[fc.NSFileSystemFileNumber] = [fc.NSNumber numberWithUnsignedLongLong:(unsigned long long)st->st_ino];
    }
    if (fc.NSFileOwnerAccountID != nil) {
        dict[fc.NSFileOwnerAccountID] = [fc.NSNumber numberWithUnsignedLong:(unsigned long)st->st_uid];
    }
    if (fc.NSFileGroupOwnerAccountID != nil) {
        dict[fc.NSFileGroupOwnerAccountID] = [fc.NSNumber numberWithUnsignedLong:(unsigned long)st->st_gid];
    }
    if (fc.NSFileModificationDate != nil) {
        dict[fc.NSFileModificationDate] = date_from_timespec(st->st_mtimespec);
    }
    if (fc.NSFileCreationDate != nil) {
        struct timespec birth = st->st_birthtimespec.tv_sec != 0 ? st->st_birthtimespec : st->st_mtimespec;
        dict[fc.NSFileCreationDate] = date_from_timespec(birth);
    }
    if (fc.NSFileExtensionHidden != nil) {
        dict[fc.NSFileExtensionHidden] = [fc.NSNumber numberWithBool:NO];
    }
    if (fc.NSFileImmutable != nil && (st->st_flags & (UF_IMMUTABLE | SF_IMMUTABLE)) != 0) {
        dict[fc.NSFileImmutable] = [fc.NSNumber numberWithBool:YES];
    }
    if (fc.NSFileAppendOnly != nil && (st->st_flags & (UF_APPEND | SF_APPEND)) != 0) {
        dict[fc.NSFileAppendOnly] = [fc.NSNumber numberWithBool:YES];
    }
    const struct darwin_directory *directory = darwin_directory_lock(&darwin_runtime);
    const user_entry *user = darwin_user_by_uid(directory, st->st_uid);
    const group_entry *group = darwin_group_by_gid(directory, st->st_gid);
    NSString *owner_name = user != nullptr ? ns_string(user->name) : nil;
    NSString *group_name = group != nullptr ? ns_string(group->name) : nil;
    darwin_directory_unlock(&darwin_runtime);
    if (fc.NSFileOwnerAccountName != nil && owner_name != nil) {
        dict[fc.NSFileOwnerAccountName] = owner_name;
    }
    if (fc.NSFileGroupOwnerAccountName != nil && group_name != nil) {
        dict[fc.NSFileGroupOwnerAccountName] = group_name;
    }
    return dict;
}

static bool apply_attributes(const char *guest, NSDictionary *attributes, NSError *__autoreleasing *error,
                             NSString *display_path) {
    if (attributes == nil || attributes.count == 0) {
        return true;
    }
    struct stat st;
    if (shim_lstat(guest, &st) != 0) {
        set_error(error, errno, true, display_path);
        return false;
    }
    int at_flags = S_ISLNK(st.st_mode) ? AT_SYMLINK_NOFOLLOW : 0;

    uid_t uid = (uid_t)-1;
    gid_t gid = (gid_t)-1;
    NSNumber *owner_id = fc.NSFileOwnerAccountID != nil ? attributes[fc.NSFileOwnerAccountID] : nil;
    NSNumber *group_id = fc.NSFileGroupOwnerAccountID != nil ? attributes[fc.NSFileGroupOwnerAccountID] : nil;
    if (owner_id != nil) {
        uid = (uid_t)owner_id.unsignedIntValue;
    } else if (fc.NSFileOwnerAccountName != nil && attributes[fc.NSFileOwnerAccountName] != nil) {
        NSString *name = attributes[fc.NSFileOwnerAccountName];
        const struct darwin_directory *dir = darwin_directory_lock(&darwin_runtime);
        const user_entry *user = darwin_user_by_name(dir, name.UTF8String);
        if (user != nullptr) {
            uid = user->uid;
        }
        darwin_directory_unlock(&darwin_runtime);
    }
    if (group_id != nil) {
        gid = (gid_t)group_id.unsignedIntValue;
    } else if (fc.NSFileGroupOwnerAccountName != nil && attributes[fc.NSFileGroupOwnerAccountName] != nil) {
        NSString *name = attributes[fc.NSFileGroupOwnerAccountName];
        const struct darwin_directory *dir = darwin_directory_lock(&darwin_runtime);
        const group_entry *group = darwin_group_by_name(dir, name.UTF8String);
        if (group != nullptr) {
            gid = group->gid;
        }
        darwin_directory_unlock(&darwin_runtime);
    }
    if ((uid != (uid_t)-1 || gid != (gid_t)-1) && shim_fchownat(AT_FDCWD, guest, uid, gid, at_flags) != 0) {
        set_error(error, errno, true, display_path);
        return false;
    }

    NSNumber *perms = fc.NSFilePosixPermissions != nil ? attributes[fc.NSFilePosixPermissions] : nil;
    if (perms != nil && shim_fchmodat(AT_FDCWD, guest, (mode_t)(perms.unsignedLongValue & 07777), at_flags) != 0) {
        set_error(error, errno, true, display_path);
        return false;
    }

    NSDate *mod_date = fc.NSFileModificationDate != nil ? attributes[fc.NSFileModificationDate] : nil;
    if (mod_date != nil) {
        struct timespec times[2] = {st.st_atimespec, timespec_from_date(mod_date)};
        if (shim_utimensat(AT_FDCWD, guest, times, at_flags) != 0) {
            set_error(error, errno, true, display_path);
            return false;
        }
    }

    NSDate *cr_date = fc.NSFileCreationDate != nil ? attributes[fc.NSFileCreationDate] : nil;
    if (cr_date != nil) {
        struct attrlist list = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_CRTIME};
        struct timespec crtime = timespec_from_date(cr_date);
        if (shim_setattrlist(guest, &list, &crtime, sizeof(crtime), S_ISLNK(st.st_mode) ? FSOPT_NOFOLLOW : 0) != 0) {
            set_error(error, errno, true, display_path);
            return false;
        }
    }

    uint32_t flags = st.st_flags;
    bool flags_changed = false;
    NSNumber *immutable = fc.NSFileImmutable != nil ? attributes[fc.NSFileImmutable] : nil;
    if (immutable != nil) {
        flags = immutable.boolValue ? (flags | UF_IMMUTABLE) : (flags & ~(uint32_t)UF_IMMUTABLE);
        flags_changed = true;
    }
    NSNumber *append_only = fc.NSFileAppendOnly != nil ? attributes[fc.NSFileAppendOnly] : nil;
    if (append_only != nil) {
        flags = append_only.boolValue ? (flags | UF_APPEND) : (flags & ~(uint32_t)UF_APPEND);
        flags_changed = true;
    }
    if (flags_changed && shim_fchflagsat(AT_FDCWD, guest, flags, at_flags) != 0) {
        set_error(error, errno, true, display_path);
        return false;
    }
    return true;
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

// MARK: - Cross-boundary host <-> container copy

typedef struct {
    bool is_guest;
    char path[PATH_MAX];
} file_side;

static bool resolve_side_path(NSString *path, file_side *side) {
    char raw[PATH_MAX];
    if (path == nil || path.length == 0 || ![path getFileSystemRepresentation:raw maxLength:PATH_MAX]) {
        errno = ENOENT;
        return false;
    }
    const char *alias = darwin_host_path_alias(raw);
    if (alias != nullptr) {
        side->is_guest = true;
        return strlcpy(side->path, alias, sizeof(side->path)) < sizeof(side->path);
    }
    char guest[DARWIN_PATH_MAX];
    if (darwin_path_to_guest(raw, guest)) {
        side->is_guest = true;
        return strlcpy(side->path, guest, sizeof(side->path)) < sizeof(side->path);
    }
    side->is_guest = false;
    return strlcpy(side->path, raw, sizeof(side->path)) < sizeof(side->path);
}

static int side_lstat(const file_side *side, struct stat *st) {
    return side->is_guest ? shim_lstat(side->path, st) : (lstat)(side->path, st);
}

static int side_copy_tree(const file_side *src, const file_side *dst) {
    struct stat st;
    if (side_lstat(src, &st) != 0) {
        return -1;
    }
    if (S_ISLNK(st.st_mode)) {
        char target[PATH_MAX];
        ssize_t n = src->is_guest ? shim_readlink(src->path, target, sizeof(target) - 1)
                                  : (readlink)(src->path, target, sizeof(target) - 1);
        if (n < 0) {
            return -1;
        }
        target[n] = '\0';
        return dst->is_guest ? shim_symlinkat(target, AT_FDCWD, dst->path) : (symlink)(target, dst->path);
    }
    if (S_ISDIR(st.st_mode)) {
        mode_t mode = (st.st_mode & ACCESSPERMS) | S_IRWXU;
        if ((dst->is_guest ? shim_mkdirat(AT_FDCWD, dst->path, mode) : (mkdir)(dst->path, mode)) != 0) {
            return -1;
        }
        DIR *dir = src->is_guest ? shim_opendir(src->path) : (opendir)(src->path);
        if (dir == nullptr) {
            return -1;
        }
        int err = 0;
        for (struct dirent *entry; (entry = src->is_guest ? shim_readdir(dir) : (readdir)(dir)) != nullptr;) {
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
                continue;
            }
            file_side child_src = {.is_guest = src->is_guest};
            file_side child_dst = {.is_guest = dst->is_guest};
            if (!join_path(src->path, entry->d_name, child_src.path) ||
                !join_path(dst->path, entry->d_name, child_dst.path)) {
                err = ENAMETOOLONG;
                break;
            }
            if (side_copy_tree(&child_src, &child_dst) != 0) {
                err = errno;
                break;
            }
        }
        if (src->is_guest) {
            darwin_closedir(dir);
        } else {
            (closedir)(dir);
        }
        if (err != 0) {
            errno = err;
            return -1;
        }
        if (dst->is_guest) {
            shim_fchmodat(AT_FDCWD, dst->path, st.st_mode & ACCESSPERMS, 0);
        } else {
            (chmod)(dst->path, st.st_mode & ACCESSPERMS);
        }
        return 0;
    }
    int in_fd = src->is_guest ? shim_open(src->path, O_RDONLY | O_CLOEXEC, 0) : (open)(src->path, O_RDONLY | O_CLOEXEC);
    if (in_fd < 0) {
        return -1;
    }
    int out_fd = dst->is_guest ? shim_open(dst->path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, st.st_mode & ACCESSPERMS)
                               : (open)(dst->path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, st.st_mode & ACCESSPERMS);
    if (out_fd < 0) {
        int saved = errno;
        src->is_guest ? shim_close(in_fd) : (close)(in_fd);
        errno = saved;
        return -1;
    }

    enum : size_t { COPY_BUF = 64 << 10 };

    uint8_t *buf = runtime_malloc(COPY_BUF);
    int err = buf == nullptr ? ENOMEM : 0;
    while (err == 0) {
        ssize_t n = src->is_guest ? darwin_fd_read(in_fd, buf, COPY_BUF) : (read)(in_fd, buf, COPY_BUF);
        if (n == 0) {
            break;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            err = errno;
            break;
        }
        for (ssize_t done = 0; done < n;) {
            ssize_t w = dst->is_guest ? darwin_fd_write(out_fd, buf + done, (size_t)(n - done))
                                      : (write)(out_fd, buf + done, (size_t)(n - done));
            if (w < 0) {
                if (errno == EINTR) {
                    continue;
                }
                err = errno;
                break;
            }
            done += w;
        }
    }
    runtime_free(buf);
    if (dst->is_guest) {
        if (shim_close(out_fd) != 0 && err == 0) {
            err = errno;
        }
    } else if ((close)(out_fd) != 0 && err == 0) {
        err = errno;
    }
    src->is_guest ? shim_close(in_fd) : (close)(in_fd);
    if (err != 0) {
        errno = err;
        return -1;
    }
    return 0;
}

static int side_remove_tree(const file_side *side) {
    return side->is_guest ? shim_removefile(side->path, nullptr, REMOVEFILE_RECURSIVE)
                          : removefile(side->path, nullptr, REMOVEFILE_RECURSIVE);
}

// MARK: - Directory enumerator

typedef struct {
    char *guest_dir;
    char *rel_dir;
    char **names;
    size_t count;
    size_t index;
    bool post_order;
} enum_frame;

typedef struct {
    bool url_mode;
    NSDirectoryEnumerationOptions options;
    void *error_handler;
    char root_guest[DARWIN_PATH_MAX];
    char last_guest[DARWIN_PATH_MAX];
    bool has_last;
    bool last_is_dir;
    bool last_post_order;
    bool pending_descend;
    char pending_guest[DARWIN_PATH_MAX];
    char pending_rel[DARWIN_PATH_MAX];
    NSUInteger last_level;
    enum_frame *frames;
    size_t depth;
    size_t capacity;
} enum_state;

static void enum_frame_free(enum_frame *frame) {
    process_free(frame->guest_dir);
    process_free(frame->rel_dir);
    for (size_t i = 0; i < frame->count; ++i) {
        process_free(frame->names[i]);
    }
    process_free(frame->names);
}

static int enum_name_cmp(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static bool enum_push(enum_state *state, const char *guest_dir, const char *rel_dir) {
    DIR *dir = shim_opendir(guest_dir);
    if (dir == nullptr) {
        int err = errno;
        if (state->url_mode && state->error_handler != nullptr) {
            NSURL *url = alias_url_for_guest(guest_dir, true);
            NSError *ns_err = make_error(err, false, url.path);
            BOOL (^handler)(NSURL *, NSError *) = (__bridge BOOL(^)(NSURL *, NSError *))state->error_handler;
            if (!handler(url, ns_err)) {
                while (state->depth > 0) {
                    enum_frame_free(&state->frames[--state->depth]);
                }
            }
        }
        return false;
    }
    char **names = nullptr;
    size_t count = 0;
    size_t cap = 0;
    for (struct dirent *entry; (entry = shim_readdir(dir)) != nullptr;) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        if (count == cap) {
            size_t next = cap == 0 ? 32 : cap * 2;
            char **grown = process_realloc(names, next * sizeof(*names));
            if (grown == nullptr) {
                break;
            }
            names = grown;
            cap = next;
        }
        names[count] = process_strdup(entry->d_name);
        if (names[count] != nullptr) {
            ++count;
        }
    }
    darwin_closedir(dir);
    if (count > 1) {
        qsort(names, count, sizeof(*names), enum_name_cmp);
    }
    if (state->depth == state->capacity) {
        size_t next = state->capacity == 0 ? 8 : state->capacity * 2;
        enum_frame *grown = process_realloc(state->frames, next * sizeof(*grown));
        if (grown == nullptr) {
            for (size_t i = 0; i < count; ++i) {
                process_free(names[i]);
            }
            process_free(names);
            return false;
        }
        state->frames = grown;
        state->capacity = next;
    }
    bool is_subdir = state->depth > 0;
    state->frames[state->depth++] = (enum_frame){
        .guest_dir = process_strdup(guest_dir),
        .rel_dir = process_strdup(rel_dir),
        .names = names,
        .count = count,
        .index = 0,
        .post_order = is_subdir && (state->options & NSDirectoryEnumerationIncludesDirectoriesPostOrder) != 0,
    };
    return true;
}

static enum_state **enum_state_slot(id self) {
    return (enum_state **)((char *)(__bridge void *)self + fc.enum_state_offset);
}

static id enum_next_object(id self, SEL _cmd) {
    (void)_cmd;
    enum_state *state = *enum_state_slot(self);
    if (state == nullptr) {
        return nil;
    }
    if (state->pending_descend) {
        state->pending_descend = false;
        enum_push(state, state->pending_guest, state->pending_rel);
    }
    while (state->depth > 0) {
        enum_frame *top = &state->frames[state->depth - 1];
        if (top->index >= top->count) {
            bool yield_post = top->post_order;
            char post_guest[DARWIN_PATH_MAX] = "";
            char post_rel[DARWIN_PATH_MAX] = "";
            if (yield_post) {
                strlcpy(post_guest, top->guest_dir, sizeof(post_guest));
                strlcpy(post_rel, top->rel_dir, sizeof(post_rel));
            }
            NSUInteger popped_level = state->depth - 1;
            enum_frame_free(top);
            --state->depth;
            if (yield_post) {
                strlcpy(state->last_guest, post_guest, sizeof(state->last_guest));
                state->has_last = true;
                state->last_is_dir = true;
                state->last_post_order = true;
                state->last_level = popped_level;
                return state->url_mode ? alias_url_for_guest(post_guest, true) : ns_string(post_rel);
            }
            continue;
        }
        const char *name = top->names[top->index++];
        char child_guest[DARWIN_PATH_MAX];
        if (!join_path(top->guest_dir, name, child_guest)) {
            continue;
        }
        struct stat st;
        if (shim_lstat(child_guest, &st) != 0) {
            continue;
        }
        if ((state->options & NSDirectoryEnumerationSkipsHiddenFiles) != 0 &&
            (name[0] == '.' || (st.st_flags & UF_HIDDEN) != 0)) {
            continue;
        }
        char child_rel[DARWIN_PATH_MAX];
        if (top->rel_dir[0] == '\0') {
            strlcpy(child_rel, name, sizeof(child_rel));
        } else if (snprintf(child_rel, sizeof(child_rel), "%s/%s", top->rel_dir, name) >= (int)sizeof(child_rel)) {
            continue;
        }
        bool is_dir = S_ISDIR(st.st_mode);
        strlcpy(state->last_guest, child_guest, sizeof(state->last_guest));
        state->has_last = true;
        state->last_is_dir = is_dir;
        state->last_post_order = false;
        state->last_level = state->depth;

        bool descend =
            is_dir && (state->options & NSDirectoryEnumerationSkipsSubdirectoryDescendants) == 0 &&
            ((state->options & NSDirectoryEnumerationSkipsPackageDescendants) == 0 || !is_package_name(name));
        if (descend) {
            state->pending_descend = true;
            strlcpy(state->pending_guest, child_guest, sizeof(state->pending_guest));
            strlcpy(state->pending_rel, child_rel, sizeof(state->pending_rel));
        }
        return state->url_mode ? alias_url_for_guest(child_guest, is_dir) : ns_string(child_rel);
    }
    return nil;
}

static void enum_skip_descendants(id self, SEL _cmd) {
    (void)_cmd;
    enum_state *state = *enum_state_slot(self);
    if (state != nullptr) {
        state->pending_descend = false;
    }
}

static NSUInteger enum_level(id self, SEL _cmd) {
    (void)_cmd;
    enum_state *state = *enum_state_slot(self);
    return state != nullptr ? state->last_level : 0;
}

static BOOL enum_is_post_order(id self, SEL _cmd) {
    (void)_cmd;
    enum_state *state = *enum_state_slot(self);
    return state != nullptr && state->last_post_order ? YES : NO;
}

static NSDictionary *enum_file_attributes(id self, SEL _cmd) {
    (void)_cmd;
    enum_state *state = *enum_state_slot(self);
    if (state == nullptr || !state->has_last) {
        return nil;
    }
    struct stat st;
    return shim_lstat(state->last_guest, &st) == 0 ? attributes_from_stat(&st) : nil;
}

static NSDictionary *enum_directory_attributes(id self, SEL _cmd) {
    (void)_cmd;
    enum_state *state = *enum_state_slot(self);
    if (state == nullptr) {
        return nil;
    }
    struct stat st;
    return shim_lstat(state->root_guest, &st) == 0 ? attributes_from_stat(&st) : nil;
}

static void enum_dealloc(__unsafe_unretained id self, SEL _cmd) {
    enum_state **slot = enum_state_slot(self);
    enum_state *state = *slot;
    *slot = nullptr;
    if (state != nullptr) {
        while (state->depth > 0) {
            enum_frame_free(&state->frames[--state->depth]);
        }
        process_free(state->frames);
        if (state->error_handler != nullptr) {
            id released = (__bridge_transfer id)state->error_handler;
            (void)released;
        }
        process_free(state);
    }
    struct objc_super sup = {.receiver = self, .super_class = fc.NSDirectoryEnumerator};
    ((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, _cmd);
}

static NSDirectoryEnumerator *make_enumerator(const char *guest, bool url_mode, NSDirectoryEnumerationOptions options,
                                              BOOL (^error_handler)(NSURL *, NSError *)) {
    struct stat st;
    if (shim_stat(guest, &st) != 0 || !S_ISDIR(st.st_mode)) {
        if (!url_mode) {
            return nil;
        }
        // enumeratorAtURL: still returns an enumerator and invokes errorHandler on unreadable root.
    }
    id instance = [[fc.SwiptermDirectoryEnumerator alloc] init];
    enum_state *state = process_calloc(1, sizeof(*state));
    state->url_mode = url_mode;
    state->options = options;
    if (error_handler != nil) {
        state->error_handler = (__bridge_retained void *)[error_handler copy];
    }
    strlcpy(state->root_guest, guest, sizeof(state->root_guest));
    enum_push(state, guest, "");
    *enum_state_slot(instance) = state;
    return instance;
}

// MARK: - NSFileManager swizzles

static IMP orig_fm_create_dir_path;

static BOOL fm_create_dir_path(NSFileManager *self, SEL _cmd, NSString *path, BOOL intermediates,
                               NSDictionary *attributes, NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return (
            (BOOL (*)(id, SEL, NSString *, BOOL, NSDictionary *, NSError *__autoreleasing *))orig_fm_create_dir_path)(
            self, _cmd, path, intermediates, attributes, error);
    }
    NSNumber *perms =
        (attributes != nil && fc.NSFilePosixPermissions != nil) ? attributes[fc.NSFilePosixPermissions] : nil;
    mode_t mode = perms != nil ? (mode_t)(perms.unsignedLongValue & 07777) : 0777;
    if (intermediates) {
        int err = shim_mkpath_np(guest, mode);
        if (err == EEXIST) {
            struct stat st;
            if (shim_stat(guest, &st) == 0 && S_ISDIR(st.st_mode)) {
                return YES;
            }
            set_error(error, EEXIST, true, path);
            return NO;
        }
        if (err != 0) {
            struct stat st;
            if (err == ENOTDIR && shim_stat(guest, &st) == 0 && !S_ISDIR(st.st_mode)) {
                err = EEXIST;
            }
            set_error(error, err, true, path);
            return NO;
        }
    } else if (shim_mkdirat(AT_FDCWD, guest, mode) != 0) {
        set_error(error, errno, true, path);
        return NO;
    }
    if (attributes != nil && !apply_attributes(guest, attributes, error, path)) {
        return NO;
    }
    return YES;
}

static IMP orig_fm_create_dir_url;

static BOOL fm_create_dir_url(NSFileManager *self, SEL _cmd, NSURL *url, BOOL intermediates, NSDictionary *attributes,
                              NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    if (alias_from_url(url, buf) == nullptr) {
        return ((BOOL (*)(id, SEL, NSURL *, BOOL, NSDictionary *, NSError *__autoreleasing *))orig_fm_create_dir_url)(
            self, _cmd, url, intermediates, attributes, error);
    }
    return fm_create_dir_path(self, @selector(createDirectoryAtPath:withIntermediateDirectories:attributes:error:),
                              ns_string(buf), intermediates, attributes, error);
}

static IMP orig_fm_create_symlink_path;

static BOOL fm_create_symlink_path(NSFileManager *self, SEL _cmd, NSString *path, NSString *destPath,
                                   NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return ((BOOL (*)(id, SEL, NSString *, NSString *, NSError *__autoreleasing *))orig_fm_create_symlink_path)(
            self, _cmd, path, destPath, error);
    }
    char dest_buf[PATH_MAX];
    if (destPath == nil || ![destPath getFileSystemRepresentation:dest_buf maxLength:sizeof(dest_buf)]) {
        set_error(error, EINVAL, true, path);
        return NO;
    }
    const char *dest_alias = darwin_host_path_alias(dest_buf);
    const char *target = dest_alias != nullptr ? dest_alias : dest_buf;
    if (shim_symlinkat(target, AT_FDCWD, guest) != 0) {
        set_error(error, errno, true, path);
        return NO;
    }
    return YES;
}

static IMP orig_fm_create_symlink_url;

static BOOL fm_create_symlink_url(NSFileManager *self, SEL _cmd, NSURL *url, NSURL *destURL,
                                  NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_url(url, buf);
    if (guest == nullptr) {
        return ((BOOL (*)(id, SEL, NSURL *, NSURL *, NSError *__autoreleasing *))orig_fm_create_symlink_url)(
            self, _cmd, url, destURL, error);
    }
    char dest_buf[PATH_MAX];
    NSString *dest_str = destURL.baseURL != nil ? destURL.relativePath : destURL.path;
    if (dest_str == nil || ![dest_str getFileSystemRepresentation:dest_buf maxLength:sizeof(dest_buf)]) {
        set_error(error, EINVAL, true, ns_string(buf));
        return NO;
    }
    const char *dest_alias = darwin_host_path_alias(dest_buf);
    const char *target = dest_alias != nullptr ? dest_alias : dest_buf;
    if (shim_symlinkat(target, AT_FDCWD, guest) != 0) {
        set_error(error, errno, true, ns_string(buf));
        return NO;
    }
    return YES;
}

static IMP orig_fm_dest_symlink;

static NSString *fm_dest_symlink(NSFileManager *self, SEL _cmd, NSString *path, NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return ((NSString * (*)(id, SEL, NSString *, NSError * __autoreleasing *)) orig_fm_dest_symlink)(self, _cmd,
                                                                                                         path, error);
    }
    char target[PATH_MAX];
    ssize_t n = shim_readlink(guest, target, sizeof(target) - 1);
    if (n < 0) {
        set_error(error, errno, false, path);
        return nil;
    }
    target[n] = '\0';
    return ns_string(target);
}

static IMP orig_fm_create_file;

static BOOL fm_create_file(NSFileManager *self, SEL _cmd, NSString *path, NSData *data, NSDictionary *attributes) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return ((BOOL (*)(id, SEL, NSString *, NSData *, NSDictionary *))orig_fm_create_file)(self, _cmd, path, data,
                                                                                              attributes);
    }
    NSNumber *perms =
        (attributes != nil && fc.NSFilePosixPermissions != nil) ? attributes[fc.NSFilePosixPermissions] : nil;
    mode_t mode = perms != nil ? (mode_t)(perms.unsignedLongValue & 07777) : 0666;
    int fd = shim_open(guest, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0) {
        return NO;
    }
    bool ok = write_nsdata_to_vfd(fd, data);
    if (shim_close(fd) != 0) {
        ok = false;
    }
    if (ok && attributes != nil) {
        apply_attributes(guest, attributes, nullptr, path);
    }
    return ok ? YES : NO;
}

static IMP orig_fm_remove_path;

static BOOL fm_remove_path(NSFileManager *self, SEL _cmd, NSString *path, NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return ((BOOL (*)(id, SEL, NSString *, NSError *__autoreleasing *))orig_fm_remove_path)(self, _cmd, path,
                                                                                                error);
    }
    id<NSFileManagerDelegate> delegate = self.delegate;
    if (delegate != nil && [delegate respondsToSelector:@selector(fileManager:shouldRemoveItemAtPath:)] &&
        ![delegate fileManager:self shouldRemoveItemAtPath:path]) {
        return YES;
    }
    if (shim_removefile(guest, nullptr, REMOVEFILE_RECURSIVE) != 0) {
        set_error(error, errno, true, path);
        return NO;
    }
    return YES;
}

static IMP orig_fm_remove_url;

static BOOL fm_remove_url(NSFileManager *self, SEL _cmd, NSURL *url, NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_url(url, buf);
    if (guest == nullptr) {
        return ((BOOL (*)(id, SEL, NSURL *, NSError *__autoreleasing *))orig_fm_remove_url)(self, _cmd, url, error);
    }
    id<NSFileManagerDelegate> delegate = self.delegate;
    if (delegate != nil && [delegate respondsToSelector:@selector(fileManager:shouldRemoveItemAtURL:)] &&
        ![delegate fileManager:self shouldRemoveItemAtURL:url]) {
        return YES;
    }
    if (shim_removefile(guest, nullptr, REMOVEFILE_RECURSIVE) != 0) {
        set_error(error, errno, true, ns_string(buf));
        return NO;
    }
    return YES;
}

static bool copy_sides(const file_side *src, const file_side *dst) {
    struct stat st;
    if (side_lstat(src, &st) != 0) {
        return false;
    }
    if (side_lstat(dst, &st) == 0) {
        errno = EEXIST;
        return false;
    }
    if (errno != ENOENT) {
        return false;
    }
    if (src->is_guest && dst->is_guest) {
        return shim_copyfile(src->path, dst->path, nullptr,
                             COPYFILE_ALL | COPYFILE_RECURSIVE | COPYFILE_NOFOLLOW_SRC | COPYFILE_NOFOLLOW_DST |
                                 COPYFILE_CLONE) == 0;
    }
    return side_copy_tree(src, dst) == 0;
}

static bool move_sides(const file_side *src, const file_side *dst) {
    struct stat st;
    if (side_lstat(src, &st) != 0) {
        return false;
    }
    if (side_lstat(dst, &st) == 0) {
        errno = EEXIST;
        return false;
    }
    if (errno != ENOENT) {
        return false;
    }
    if (src->is_guest && dst->is_guest) {
        if (shim_renameatx_np(AT_FDCWD, src->path, AT_FDCWD, dst->path, RENAME_EXCL) == 0) {
            return true;
        }
        if (errno != EXDEV) {
            return false;
        }
    }
    if (!copy_sides(src, dst)) {
        return false;
    }
    if (side_remove_tree(src) != 0) {
        int saved = errno;
        side_remove_tree(dst);
        errno = saved;
        return false;
    }
    return true;
}

static int link_guest_tree(const char *src, const char *dst) {
    struct stat st;
    if (shim_lstat(src, &st) != 0) {
        return -1;
    }
    if (!S_ISDIR(st.st_mode)) {
        return shim_linkat(AT_FDCWD, src, AT_FDCWD, dst, 0);
    }
    if (shim_mkdirat(AT_FDCWD, dst, (st.st_mode & ACCESSPERMS) | S_IRWXU) != 0) {
        return -1;
    }
    DIR *dir = shim_opendir(src);
    if (dir == nullptr) {
        return -1;
    }
    int err = 0;
    for (struct dirent *entry; (entry = shim_readdir(dir)) != nullptr;) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        char child_src[DARWIN_PATH_MAX], child_dst[DARWIN_PATH_MAX];
        if (!join_path(src, entry->d_name, child_src) || !join_path(dst, entry->d_name, child_dst)) {
            err = ENAMETOOLONG;
            break;
        }
        if (link_guest_tree(child_src, child_dst) != 0) {
            err = errno;
            break;
        }
    }
    darwin_closedir(dir);
    if (err != 0) {
        errno = err;
        return -1;
    }
    shim_fchmodat(AT_FDCWD, dst, st.st_mode & ACCESSPERMS, 0);
    return 0;
}

static IMP orig_fm_move_path;

static BOOL fm_move_path(NSFileManager *self, SEL _cmd, NSString *srcPath, NSString *dstPath,
                         NSError *__autoreleasing *error) {
    char sbuf[PATH_MAX], dbuf[PATH_MAX];
    if (alias_from_path(srcPath, sbuf) == nullptr && alias_from_path(dstPath, dbuf) == nullptr) {
        return ((BOOL (*)(id, SEL, NSString *, NSString *, NSError *__autoreleasing *))orig_fm_move_path)(
            self, _cmd, srcPath, dstPath, error);
    }
    id<NSFileManagerDelegate> delegate = self.delegate;
    if (delegate != nil && [delegate respondsToSelector:@selector(fileManager:shouldMoveItemAtPath:toPath:)] &&
        ![delegate fileManager:self shouldMoveItemAtPath:srcPath toPath:dstPath]) {
        return YES;
    }
    file_side src, dst;
    if (!resolve_side_path(srcPath, &src) || !resolve_side_path(dstPath, &dst) || !move_sides(&src, &dst)) {
        set_error(error, errno, true, dstPath);
        return NO;
    }
    return YES;
}

static IMP orig_fm_move_url;

static BOOL fm_move_url(NSFileManager *self, SEL _cmd, NSURL *srcURL, NSURL *dstURL, NSError *__autoreleasing *error) {
    char sbuf[PATH_MAX], dbuf[PATH_MAX];
    if (alias_from_url(srcURL, sbuf) == nullptr && alias_from_url(dstURL, dbuf) == nullptr) {
        return ((BOOL (*)(id, SEL, NSURL *, NSURL *, NSError *__autoreleasing *))orig_fm_move_url)(self, _cmd, srcURL,
                                                                                                   dstURL, error);
    }
    id<NSFileManagerDelegate> delegate = self.delegate;
    if (delegate != nil && [delegate respondsToSelector:@selector(fileManager:shouldMoveItemAtURL:toURL:)] &&
        ![delegate fileManager:self shouldMoveItemAtURL:srcURL toURL:dstURL]) {
        return YES;
    }
    file_side src, dst;
    if (!resolve_side_path(srcURL.path, &src) || !resolve_side_path(dstURL.path, &dst) || !move_sides(&src, &dst)) {
        set_error(error, errno, true, dstURL.path);
        return NO;
    }
    return YES;
}

static IMP orig_fm_copy_path;

static BOOL fm_copy_path(NSFileManager *self, SEL _cmd, NSString *srcPath, NSString *dstPath,
                         NSError *__autoreleasing *error) {
    char sbuf[PATH_MAX], dbuf[PATH_MAX];
    if (alias_from_path(srcPath, sbuf) == nullptr && alias_from_path(dstPath, dbuf) == nullptr) {
        return ((BOOL (*)(id, SEL, NSString *, NSString *, NSError *__autoreleasing *))orig_fm_copy_path)(
            self, _cmd, srcPath, dstPath, error);
    }
    id<NSFileManagerDelegate> delegate = self.delegate;
    if (delegate != nil && [delegate respondsToSelector:@selector(fileManager:shouldCopyItemAtPath:toPath:)] &&
        ![delegate fileManager:self shouldCopyItemAtPath:srcPath toPath:dstPath]) {
        return YES;
    }
    file_side src, dst;
    if (!resolve_side_path(srcPath, &src) || !resolve_side_path(dstPath, &dst) || !copy_sides(&src, &dst)) {
        set_error(error, errno, true, dstPath);
        return NO;
    }
    return YES;
}

static IMP orig_fm_copy_url;

static BOOL fm_copy_url(NSFileManager *self, SEL _cmd, NSURL *srcURL, NSURL *dstURL, NSError *__autoreleasing *error) {
    char sbuf[PATH_MAX], dbuf[PATH_MAX];
    if (alias_from_url(srcURL, sbuf) == nullptr && alias_from_url(dstURL, dbuf) == nullptr) {
        return ((BOOL (*)(id, SEL, NSURL *, NSURL *, NSError *__autoreleasing *))orig_fm_copy_url)(self, _cmd, srcURL,
                                                                                                   dstURL, error);
    }
    id<NSFileManagerDelegate> delegate = self.delegate;
    if (delegate != nil && [delegate respondsToSelector:@selector(fileManager:shouldCopyItemAtURL:toURL:)] &&
        ![delegate fileManager:self shouldCopyItemAtURL:srcURL toURL:dstURL]) {
        return YES;
    }
    file_side src, dst;
    if (!resolve_side_path(srcURL.path, &src) || !resolve_side_path(dstURL.path, &dst) || !copy_sides(&src, &dst)) {
        set_error(error, errno, true, dstURL.path);
        return NO;
    }
    return YES;
}

static IMP orig_fm_link_path;

static BOOL fm_link_path(NSFileManager *self, SEL _cmd, NSString *srcPath, NSString *dstPath,
                         NSError *__autoreleasing *error) {
    char sbuf[PATH_MAX], dbuf[PATH_MAX];
    if (alias_from_path(srcPath, sbuf) == nullptr && alias_from_path(dstPath, dbuf) == nullptr) {
        return ((BOOL (*)(id, SEL, NSString *, NSString *, NSError *__autoreleasing *))orig_fm_link_path)(
            self, _cmd, srcPath, dstPath, error);
    }
    id<NSFileManagerDelegate> delegate = self.delegate;
    if (delegate != nil && [delegate respondsToSelector:@selector(fileManager:shouldLinkItemAtPath:toPath:)] &&
        ![delegate fileManager:self shouldLinkItemAtPath:srcPath toPath:dstPath]) {
        return YES;
    }
    file_side src, dst;
    if (!resolve_side_path(srcPath, &src) || !resolve_side_path(dstPath, &dst)) {
        set_error(error, errno, true, dstPath);
        return NO;
    }
    if (!src.is_guest || !dst.is_guest) {
        set_error(error, EXDEV, true, dstPath);
        return NO;
    }
    if (link_guest_tree(src.path, dst.path) != 0) {
        set_error(error, errno, true, dstPath);
        return NO;
    }
    return YES;
}

static IMP orig_fm_link_url;

static BOOL fm_link_url(NSFileManager *self, SEL _cmd, NSURL *srcURL, NSURL *dstURL, NSError *__autoreleasing *error) {
    char sbuf[PATH_MAX], dbuf[PATH_MAX];
    if (alias_from_url(srcURL, sbuf) == nullptr && alias_from_url(dstURL, dbuf) == nullptr) {
        return ((BOOL (*)(id, SEL, NSURL *, NSURL *, NSError *__autoreleasing *))orig_fm_link_url)(self, _cmd, srcURL,
                                                                                                   dstURL, error);
    }
    id<NSFileManagerDelegate> delegate = self.delegate;
    if (delegate != nil && [delegate respondsToSelector:@selector(fileManager:shouldLinkItemAtURL:toURL:)] &&
        ![delegate fileManager:self shouldLinkItemAtURL:srcURL toURL:dstURL]) {
        return YES;
    }
    return fm_link_path(self, @selector(linkItemAtPath:toPath:error:), srcURL.path, dstURL.path, error);
}

static IMP orig_fm_contents_dir_path;

static NSArray *fm_contents_dir_path(NSFileManager *self, SEL _cmd, NSString *path, NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return ((NSArray * (*)(id, SEL, NSString *, NSError * __autoreleasing *))
                    orig_fm_contents_dir_path)(self, _cmd, path, error);
    }
    DIR *dir = shim_opendir(guest);
    if (dir == nullptr) {
        set_error(error, errno, false, path);
        return nil;
    }
    NSMutableArray *items = [fc.NSMutableArray array];
    for (struct dirent *entry; (entry = shim_readdir(dir)) != nullptr;) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        NSString *name = ns_string(entry->d_name);
        if (name != nil) {
            [items addObject:name];
        }
    }
    darwin_closedir(dir);
    return items;
}

static IMP orig_fm_contents_dir_url;

static NSArray *fm_contents_dir_url(NSFileManager *self, SEL _cmd, NSURL *url, NSArray *keys,
                                    NSDirectoryEnumerationOptions options, NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_url(url, buf);
    if (guest == nullptr) {
        return ((NSArray * (*)(id, SEL, NSURL *, NSArray *, NSDirectoryEnumerationOptions, NSError * __autoreleasing *))
                    orig_fm_contents_dir_url)(self, _cmd, url, keys, options, error);
    }
    DIR *dir = shim_opendir(guest);
    if (dir == nullptr) {
        set_error(error, errno, false, ns_string(buf));
        return nil;
    }
    NSMutableArray *items = [fc.NSMutableArray array];
    bool skip_hidden = (options & NSDirectoryEnumerationSkipsHiddenFiles) != 0;
    for (struct dirent *entry; (entry = shim_readdir(dir)) != nullptr;) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        char child_guest[DARWIN_PATH_MAX];
        if (!join_path(guest, entry->d_name, child_guest)) {
            continue;
        }
        struct stat st;
        bool has_stat = false;
        if (skip_hidden) {
            if (entry->d_name[0] == '.') {
                continue;
            }
            if (shim_lstat(child_guest, &st) == 0) {
                has_stat = true;
                if ((st.st_flags & UF_HIDDEN) != 0) {
                    continue;
                }
            }
        }
        bool is_dir = false;
        if (entry->d_type == DT_DIR) {
            is_dir = true;
        } else if (entry->d_type == DT_UNKNOWN) {
            if (!has_stat) {
                has_stat = shim_lstat(child_guest, &st) == 0;
            }
            is_dir = has_stat && S_ISDIR(st.st_mode);
        }
        NSURL *child_url = alias_url_for_guest(child_guest, is_dir);
        if (child_url != nil) {
            [items addObject:child_url];
        }
    }
    darwin_closedir(dir);
    return items;
}

static IMP orig_fm_enum_path;

static NSDirectoryEnumerator *fm_enum_path(NSFileManager *self, SEL _cmd, NSString *path) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return ((NSDirectoryEnumerator * (*)(id, SEL, NSString *)) orig_fm_enum_path)(self, _cmd, path);
    }
    return make_enumerator(guest, false, 0, nil);
}

static IMP orig_fm_enum_url;

static NSDirectoryEnumerator *fm_enum_url(NSFileManager *self, SEL _cmd, NSURL *url, NSArray *keys,
                                          NSDirectoryEnumerationOptions options,
                                          BOOL (^errorHandler)(NSURL *, NSError *)) {
    char buf[PATH_MAX];
    const char *guest = alias_from_url(url, buf);
    if (guest == nullptr) {
        return ((NSDirectoryEnumerator *
                 (*)(id, SEL, NSURL *, NSArray *, NSDirectoryEnumerationOptions, BOOL(^)(NSURL *, NSError *)))
                    orig_fm_enum_url)(self, _cmd, url, keys, options, errorHandler);
    }
    return make_enumerator(guest, true, options, errorHandler);
}

static IMP orig_fm_subpaths_dir;

static NSArray *fm_subpaths_dir(NSFileManager *self, SEL _cmd, NSString *path, NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return ((NSArray * (*)(id, SEL, NSString *, NSError * __autoreleasing *)) orig_fm_subpaths_dir)(self, _cmd,
                                                                                                        path, error);
    }
    struct stat st;
    if (shim_stat(guest, &st) != 0) {
        set_error(error, errno, false, path);
        return nil;
    }
    if (!S_ISDIR(st.st_mode)) {
        set_error(error, ENOTDIR, false, path);
        return nil;
    }
    NSDirectoryEnumerator *enumerator = make_enumerator(guest, false, 0, nil);
    NSMutableArray *result = [fc.NSMutableArray array];
    for (NSString *rel = [enumerator nextObject]; rel != nil; rel = [enumerator nextObject]) {
        [result addObject:rel];
    }
    return result;
}

static IMP orig_fm_subpaths;

static NSArray *fm_subpaths(NSFileManager *self, SEL _cmd, NSString *path) {
    char buf[PATH_MAX];
    if (alias_from_path(path, buf) == nullptr) {
        return ((NSArray * (*)(id, SEL, NSString *)) orig_fm_subpaths)(self, _cmd, path);
    }
    return fm_subpaths_dir(self, @selector(subpathsOfDirectoryAtPath:error:), path, nullptr);
}

static IMP orig_fm_attrs;

static NSDictionary *fm_attrs(NSFileManager *self, SEL _cmd, NSString *path, NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return ((NSDictionary * (*)(id, SEL, NSString *, NSError * __autoreleasing *)) orig_fm_attrs)(self, _cmd, path,
                                                                                                      error);
    }
    struct stat st;
    if (shim_lstat(guest, &st) != 0) {
        set_error(error, errno, false, path);
        return nil;
    }
    return attributes_from_stat(&st);
}

static IMP orig_fm_set_attrs;

static BOOL fm_set_attrs(NSFileManager *self, SEL _cmd, NSDictionary *attributes, NSString *path,
                         NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return ((BOOL (*)(id, SEL, NSDictionary *, NSString *, NSError *__autoreleasing *))orig_fm_set_attrs)(
            self, _cmd, attributes, path, error);
    }
    return apply_attributes(guest, attributes, error, path) ? YES : NO;
}

static IMP orig_fm_fs_attrs;

static NSDictionary *fm_fs_attrs(NSFileManager *self, SEL _cmd, NSString *path, NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return ((NSDictionary * (*)(id, SEL, NSString *, NSError * __autoreleasing *)) orig_fm_fs_attrs)(self, _cmd,
                                                                                                         path, error);
    }
    struct statfs fs;
    if (shim_statfs(guest, &fs) != 0) {
        set_error(error, errno, false, path);
        return nil;
    }
    NSMutableDictionary *dict = [fc.NSMutableDictionary dictionary];
    if (fc.NSFileSystemSize != nil) {
        dict[fc.NSFileSystemSize] =
            [fc.NSNumber numberWithUnsignedLongLong:(unsigned long long)fs.f_blocks * (unsigned long long)fs.f_bsize];
    }
    if (fc.NSFileSystemFreeSize != nil) {
        dict[fc.NSFileSystemFreeSize] =
            [fc.NSNumber numberWithUnsignedLongLong:(unsigned long long)fs.f_bavail * (unsigned long long)fs.f_bsize];
    }
    if (fc.NSFileSystemNodes != nil) {
        dict[fc.NSFileSystemNodes] = [fc.NSNumber numberWithUnsignedLongLong:(unsigned long long)fs.f_files];
    }
    if (fc.NSFileSystemFreeNodes != nil) {
        dict[fc.NSFileSystemFreeNodes] = [fc.NSNumber numberWithUnsignedLongLong:(unsigned long long)fs.f_ffree];
    }
    if (fc.NSFileSystemNumber != nil) {
        dict[fc.NSFileSystemNumber] = [fc.NSNumber numberWithLong:(long)fs.f_fsid.val[0]];
    }
    return dict;
}

static IMP orig_fm_exists;

static BOOL fm_exists(NSFileManager *self, SEL _cmd, NSString *path) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return ((BOOL (*)(id, SEL, NSString *))orig_fm_exists)(self, _cmd, path);
    }
    struct stat st;
    return shim_stat(guest, &st) == 0 ? YES : NO;
}

static IMP orig_fm_exists_is_dir;

static BOOL fm_exists_is_dir(NSFileManager *self, SEL _cmd, NSString *path, BOOL *isDirectory) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return ((BOOL (*)(id, SEL, NSString *, BOOL *))orig_fm_exists_is_dir)(self, _cmd, path, isDirectory);
    }
    struct stat st;
    if (shim_stat(guest, &st) == 0) {
        if (isDirectory != nullptr) {
            *isDirectory = S_ISDIR(st.st_mode) ? YES : NO;
        }
        return YES;
    }
    if (isDirectory != nullptr) {
        *isDirectory = NO;
    }
    return NO;
}

static IMP orig_fm_is_readable;

static BOOL fm_is_readable(NSFileManager *self, SEL _cmd, NSString *path) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return ((BOOL (*)(id, SEL, NSString *))orig_fm_is_readable)(self, _cmd, path);
    }
    return shim_faccessat(AT_FDCWD, guest, R_OK, AT_EACCESS) == 0 ? YES : NO;
}

static IMP orig_fm_is_writable;

static BOOL fm_is_writable(NSFileManager *self, SEL _cmd, NSString *path) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return ((BOOL (*)(id, SEL, NSString *))orig_fm_is_writable)(self, _cmd, path);
    }
    return shim_faccessat(AT_FDCWD, guest, W_OK, AT_EACCESS) == 0 ? YES : NO;
}

static IMP orig_fm_is_executable;

static BOOL fm_is_executable(NSFileManager *self, SEL _cmd, NSString *path) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return ((BOOL (*)(id, SEL, NSString *))orig_fm_is_executable)(self, _cmd, path);
    }
    return shim_faccessat(AT_FDCWD, guest, X_OK, AT_EACCESS) == 0 ? YES : NO;
}

static IMP orig_fm_is_deletable;

static BOOL fm_is_deletable(NSFileManager *self, SEL _cmd, NSString *path) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return ((BOOL (*)(id, SEL, NSString *))orig_fm_is_deletable)(self, _cmd, path);
    }
    return shim_faccessat(AT_FDCWD, guest, _DELETE_OK, AT_EACCESS) == 0 ? YES : NO;
}

static IMP orig_fm_contents;

static NSData *fm_contents(NSFileManager *self, SEL _cmd, NSString *path) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return ((NSData * (*)(id, SEL, NSString *)) orig_fm_contents)(self, _cmd, path);
    }
    size_t length = 0;
    uint8_t *bytes = read_guest_bytes(guest, NSUIntegerMax, &length);
    if (bytes == nullptr) {
        return nil;
    }
    if (length == 0) {
        guest_free(bytes);
        return [fc.NSData data];
    }
    return [fc.NSData dataWithBytesNoCopy:bytes length:length freeWhenDone:YES];
}

static bool contents_equal_sides(const file_side *a, const file_side *b) {
    struct stat sa, sb;
    if (side_lstat(a, &sa) != 0 || side_lstat(b, &sb) != 0) {
        return false;
    }
    if ((sa.st_mode & S_IFMT) != (sb.st_mode & S_IFMT)) {
        return false;
    }
    if (S_ISLNK(sa.st_mode)) {
        char ta[PATH_MAX], tb[PATH_MAX];
        ssize_t na = a->is_guest ? shim_readlink(a->path, ta, sizeof(ta) - 1) : (readlink)(a->path, ta, sizeof(ta) - 1);
        ssize_t nb = b->is_guest ? shim_readlink(b->path, tb, sizeof(tb) - 1) : (readlink)(b->path, tb, sizeof(tb) - 1);
        return na >= 0 && na == nb && memcmp(ta, tb, (size_t)na) == 0;
    }
    if (S_ISREG(sa.st_mode)) {
        if (sa.st_size != sb.st_size) {
            return false;
        }
        int fa = a->is_guest ? shim_open(a->path, O_RDONLY | O_CLOEXEC, 0) : (open)(a->path, O_RDONLY | O_CLOEXEC);
        int fb = b->is_guest ? shim_open(b->path, O_RDONLY | O_CLOEXEC, 0) : (open)(b->path, O_RDONLY | O_CLOEXEC);
        if (fa < 0 || fb < 0) {
            if (fa >= 0) {
                a->is_guest ? shim_close(fa) : (close)(fa);
            }
            if (fb >= 0) {
                b->is_guest ? shim_close(fb) : (close)(fb);
            }
            return false;
        }
        uint8_t ba[8192], bb[8192];
        bool equal = true;
        off_t remaining = sa.st_size;
        while (remaining > 0 && equal) {
            size_t want = (size_t)MIN(remaining, (off_t)sizeof(ba));
            size_t got_a = 0, got_b = 0;
            while (got_a < want) {
                ssize_t n =
                    a->is_guest ? darwin_fd_read(fa, ba + got_a, want - got_a) : (read)(fa, ba + got_a, want - got_a);
                if (n <= 0) {
                    if (n < 0 && errno == EINTR) {
                        continue;
                    }
                    equal = false;
                    break;
                }
                got_a += (size_t)n;
            }
            while (equal && got_b < want) {
                ssize_t n =
                    b->is_guest ? darwin_fd_read(fb, bb + got_b, want - got_b) : (read)(fb, bb + got_b, want - got_b);
                if (n <= 0) {
                    if (n < 0 && errno == EINTR) {
                        continue;
                    }
                    equal = false;
                    break;
                }
                got_b += (size_t)n;
            }
            if (equal && memcmp(ba, bb, want) != 0) {
                equal = false;
            }
            remaining -= (off_t)want;
        }
        a->is_guest ? shim_close(fa) : (close)(fa);
        b->is_guest ? shim_close(fb) : (close)(fb);
        return equal;
    }
    if (S_ISDIR(sa.st_mode)) {
        DIR *da = a->is_guest ? shim_opendir(a->path) : (opendir)(a->path);
        DIR *db = b->is_guest ? shim_opendir(b->path) : (opendir)(b->path);
        if (da == nullptr || db == nullptr) {
            if (da != nullptr) {
                a->is_guest ? darwin_closedir(da) : (closedir)(da);
            }
            if (db != nullptr) {
                b->is_guest ? darwin_closedir(db) : (closedir)(db);
            }
            return false;
        }
        size_t count_a = 0, count_b = 0;
        bool equal = true;
        for (struct dirent *entry; (entry = a->is_guest ? shim_readdir(da) : (readdir)(da)) != nullptr;) {
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
                continue;
            }
            ++count_a;
            file_side ca = {.is_guest = a->is_guest}, cb = {.is_guest = b->is_guest};
            if (!join_path(a->path, entry->d_name, ca.path) || !join_path(b->path, entry->d_name, cb.path) ||
                !contents_equal_sides(&ca, &cb)) {
                equal = false;
                break;
            }
        }
        if (equal) {
            for (struct dirent *entry; (entry = b->is_guest ? shim_readdir(db) : (readdir)(db)) != nullptr;) {
                if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
                    continue;
                }
                ++count_b;
            }
            equal = count_a == count_b;
        }
        a->is_guest ? darwin_closedir(da) : (closedir)(da);
        b->is_guest ? darwin_closedir(db) : (closedir)(db);
        return equal;
    }
    return false;
}

static IMP orig_fm_contents_equal;

static BOOL fm_contents_equal(NSFileManager *self, SEL _cmd, NSString *path1, NSString *path2) {
    char b1[PATH_MAX], b2[PATH_MAX];
    if (alias_from_path(path1, b1) == nullptr && alias_from_path(path2, b2) == nullptr) {
        return ((BOOL (*)(id, SEL, NSString *, NSString *))orig_fm_contents_equal)(self, _cmd, path1, path2);
    }
    file_side s1, s2;
    if (!resolve_side_path(path1, &s1) || !resolve_side_path(path2, &s2)) {
        return NO;
    }
    return contents_equal_sides(&s1, &s2) ? YES : NO;
}

static IMP orig_fm_replace_url;

static BOOL fm_replace_url(NSFileManager *self, SEL _cmd, NSURL *originalItemURL, NSURL *newItemURL,
                           NSString *backupItemName, NSFileManagerItemReplacementOptions options,
                           NSURL *__autoreleasing *resultingURL, NSError *__autoreleasing *error) {
    char obuf[PATH_MAX], nbuf[PATH_MAX];
    if (alias_from_url(originalItemURL, obuf) == nullptr && alias_from_url(newItemURL, nbuf) == nullptr) {
        return ((BOOL (*)(id, SEL, NSURL *, NSURL *, NSString *, NSFileManagerItemReplacementOptions,
                          NSURL *__autoreleasing *, NSError *__autoreleasing *))orig_fm_replace_url)(
            self, _cmd, originalItemURL, newItemURL, backupItemName, options, resultingURL, error);
    }
    file_side orig_side, new_side;
    if (!resolve_side_path(originalItemURL.path, &orig_side) || !resolve_side_path(newItemURL.path, &new_side)) {
        set_error(error, errno, true, originalItemURL.path);
        return NO;
    }
    struct stat new_st;
    if (side_lstat(&new_side, &new_st) != 0) {
        set_error(error, errno, false, newItemURL.path);
        return NO;
    }
    struct stat orig_st;
    bool orig_exists = side_lstat(&orig_side, &orig_st) == 0;
    if (!orig_exists && errno != ENOENT) {
        set_error(error, errno, true, originalItemURL.path);
        return NO;
    }

    char parent[DARWIN_PATH_MAX];
    if (!parent_path(orig_side.path, parent)) {
        set_error(error, errno, true, originalItemURL.path);
        return NO;
    }
    file_side backup_side = {.is_guest = orig_side.is_guest};
    bool made_backup = false;
    bool explicit_backup = backupItemName != nil && backupItemName.length > 0;
    if (orig_exists) {
        if (explicit_backup) {
            char bname[NAME_MAX + 1];
            if (![backupItemName getFileSystemRepresentation:bname maxLength:sizeof(bname)] ||
                !join_path(parent, bname, backup_side.path)) {
                set_error(error, EINVAL, true, originalItemURL.path);
                return NO;
            }
            side_remove_tree(&backup_side);
        } else {
            char bname[64];
            snprintf(bname, sizeof(bname), ".swipterm-bak.%08x%08x", arc4random(), arc4random());
            if (!join_path(parent, bname, backup_side.path)) {
                set_error(error, ENAMETOOLONG, true, originalItemURL.path);
                return NO;
            }
        }
        bool need_backup = explicit_backup || S_ISDIR(orig_st.st_mode) != S_ISDIR(new_st.st_mode) ||
                           S_ISDIR(orig_st.st_mode) || !orig_side.is_guest || !new_side.is_guest;
        if (need_backup) {
            if (!move_sides(&orig_side, &backup_side)) {
                set_error(error, errno, true, originalItemURL.path);
                return NO;
            }
            made_backup = true;
        }
    }

    bool placed = false;
    if (orig_side.is_guest && new_side.is_guest) {
        if (shim_renameatx_np(AT_FDCWD, new_side.path, AT_FDCWD, orig_side.path, 0) == 0) {
            placed = true;
        } else if (errno == EXDEV) {
            if (!made_backup && orig_exists) {
                if (move_sides(&orig_side, &backup_side)) {
                    made_backup = true;
                }
            }
            placed = move_sides(&new_side, &orig_side);
        }
    } else {
        placed = move_sides(&new_side, &orig_side);
    }

    if (!placed) {
        int saved = errno;
        if (made_backup) {
            move_sides(&backup_side, &orig_side);
        }
        set_error(error, saved, true, originalItemURL.path);
        return NO;
    }

    if (orig_exists && orig_side.is_guest && (options & NSFileManagerItemReplacementUsingNewMetadataOnly) == 0 &&
        !S_ISLNK(new_st.st_mode)) {
        struct attrlist list = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_CRTIME};
        struct timespec crtime = orig_st.st_birthtimespec;
        if (crtime.tv_sec != 0) {
            shim_setattrlist(orig_side.path, &list, &crtime, sizeof(crtime), 0);
        }
    }
    if (made_backup && (!explicit_backup || (options & NSFileManagerItemReplacementWithoutDeletingBackupItem) == 0)) {
        side_remove_tree(&backup_side);
    }
    if (resultingURL != nullptr) {
        *resultingURL = originalItemURL;
    }
    return YES;
}

static IMP orig_fm_cwd;

static NSString *fm_cwd(NSFileManager *self, SEL _cmd) {
    darwin_vfd_file dir;
    if (vfs_ready() && darwin_vfd_get_cwd(&dir)) {
        char guest[DARWIN_PATH_MAX];
        if (shim_getcwd(guest, sizeof(guest)) != nullptr) {
            NSString *alias = alias_string_for_guest(guest);
            if (alias != nil) {
                return alias;
            }
        }
    }
    return ((NSString * (*)(id, SEL)) orig_fm_cwd)(self, _cmd);
}

static IMP orig_fm_chdir;

static BOOL fm_chdir(NSFileManager *self, SEL _cmd, NSString *path) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return ((BOOL (*)(id, SEL, NSString *))orig_fm_chdir)(self, _cmd, path);
    }
    return shim_chdir(guest) == 0 ? YES : NO;
}

// MARK: - NSData swizzles

static id __attribute__((ns_returns_retained)) data_init_from_guest(id __attribute__((ns_consumed)) self,
                                                                    const char *guest, size_t max_length,
                                                                    NSError *__autoreleasing *error,
                                                                    NSString *display_path) {
    size_t length = 0;
    uint8_t *bytes = read_guest_bytes(guest, max_length, &length);
    if (bytes == nullptr) {
        set_error(error, errno, false, display_path);
        return nil;
    }
    if (length == 0) {
        guest_free(bytes);
        return [self initWithBytes:"" length:0];
    }
    return [self initWithBytesNoCopy:bytes length:length freeWhenDone:YES];
}

typedef id __attribute__((ns_returns_retained)) (*data_init_file_max_imp)(id __attribute__((ns_consumed)), SEL,
                                                                          NSString *, NSDataReadingOptions, NSUInteger,
                                                                          NSError *__autoreleasing *);
static data_init_file_max_imp orig_data_init_file_max;

static id __attribute__((ns_returns_retained)) data_init_file_max(id __attribute__((ns_consumed)) self, SEL _cmd,
                                                                  NSString *path, NSDataReadingOptions options,
                                                                  NSUInteger maxLength,
                                                                  NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return orig_data_init_file_max(self, _cmd, path, options, maxLength, error);
    }
    return data_init_from_guest(self, guest, maxLength, error, path);
}

typedef id
    __attribute__((ns_returns_retained)) (*data_init_file_opts_imp)(id __attribute__((ns_consumed)), SEL, NSString *,
                                                                    NSDataReadingOptions, NSError *__autoreleasing *);
static data_init_file_opts_imp orig_data_init_file_opts;

static id __attribute__((ns_returns_retained)) data_init_file_opts(id __attribute__((ns_consumed)) self, SEL _cmd,
                                                                   NSString *path, NSDataReadingOptions options,
                                                                   NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return orig_data_init_file_opts(self, _cmd, path, options, error);
    }
    return data_init_from_guest(self, guest, NSUIntegerMax, error, path);
}

typedef id __attribute__((ns_returns_retained)) (*data_init_file_imp)(id __attribute__((ns_consumed)), SEL, NSString *);
static data_init_file_imp orig_data_init_file;

static id __attribute__((ns_returns_retained)) data_init_file(id __attribute__((ns_consumed)) self, SEL _cmd,
                                                              NSString *path) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return orig_data_init_file(self, _cmd, path);
    }
    return data_init_from_guest(self, guest, NSUIntegerMax, nullptr, path);
}

static data_init_file_imp orig_data_init_mapped;

static id __attribute__((ns_returns_retained)) data_init_mapped(id __attribute__((ns_consumed)) self, SEL _cmd,
                                                                NSString *path) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return orig_data_init_mapped(self, _cmd, path);
    }
    return data_init_from_guest(self, guest, NSUIntegerMax, nullptr, path);
}

typedef id __attribute__((ns_returns_retained)) (*data_init_mapped_err_imp)(id __attribute__((ns_consumed)), SEL,
                                                                            NSString *, NSError *__autoreleasing *);
static data_init_mapped_err_imp orig_data_init_mapped_err;

static id __attribute__((ns_returns_retained)) data_init_mapped_err(id __attribute__((ns_consumed)) self, SEL _cmd,
                                                                    NSString *path, NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return orig_data_init_mapped_err(self, _cmd, path, error);
    }
    return data_init_from_guest(self, guest, NSUIntegerMax, error, path);
}

typedef id
    __attribute__((ns_returns_retained)) (*data_init_url_opts_imp)(id __attribute__((ns_consumed)), SEL, NSURL *,
                                                                   NSDataReadingOptions, NSError *__autoreleasing *);
static data_init_url_opts_imp orig_data_init_url_opts;

static id __attribute__((ns_returns_retained)) data_init_url_opts(id __attribute__((ns_consumed)) self, SEL _cmd,
                                                                  NSURL *url, NSDataReadingOptions options,
                                                                  NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_url(url, buf);
    if (guest == nullptr) {
        return orig_data_init_url_opts(self, _cmd, url, options, error);
    }
    return data_init_from_guest(self, guest, NSUIntegerMax, error, ns_string(buf));
}

typedef id __attribute__((ns_returns_retained)) (*data_init_url_imp)(id __attribute__((ns_consumed)), SEL, NSURL *);
static data_init_url_imp orig_data_init_url;

static id __attribute__((ns_returns_retained)) data_init_url(id __attribute__((ns_consumed)) self, SEL _cmd,
                                                             NSURL *url) {
    char buf[PATH_MAX];
    const char *guest = alias_from_url(url, buf);
    if (guest == nullptr) {
        return orig_data_init_url(self, _cmd, url);
    }
    return data_init_from_guest(self, guest, NSUIntegerMax, nullptr, ns_string(buf));
}

static IMP orig_data_write_file_atom;

static BOOL data_write_file_atom(NSData *self, SEL _cmd, NSString *path, BOOL atomically) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return ((BOOL (*)(id, SEL, NSString *, BOOL))orig_data_write_file_atom)(self, _cmd, path, atomically);
    }
    return write_data_to_guest(self, guest, atomically ? NSDataWritingAtomic : 0, nullptr, path) ? YES : NO;
}

static IMP orig_data_write_file_opts;

static BOOL data_write_file_opts(NSData *self, SEL _cmd, NSString *path, NSDataWritingOptions options,
                                 NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return ((BOOL (*)(id, SEL, NSString *, NSDataWritingOptions,
                          NSError *__autoreleasing *))orig_data_write_file_opts)(self, _cmd, path, options, error);
    }
    return write_data_to_guest(self, guest, options, error, path) ? YES : NO;
}

static IMP orig_data_write_url_atom;

static BOOL data_write_url_atom(NSData *self, SEL _cmd, NSURL *url, BOOL atomically) {
    char buf[PATH_MAX];
    const char *guest = alias_from_url(url, buf);
    if (guest == nullptr) {
        return ((BOOL (*)(id, SEL, NSURL *, BOOL))orig_data_write_url_atom)(self, _cmd, url, atomically);
    }
    return write_data_to_guest(self, guest, atomically ? NSDataWritingAtomic : 0, nullptr, ns_string(buf)) ? YES : NO;
}

static IMP orig_data_write_url_opts;

static BOOL data_write_url_opts(NSData *self, SEL _cmd, NSURL *url, NSDataWritingOptions options,
                                NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_url(url, buf);
    if (guest == nullptr) {
        return ((BOOL (*)(id, SEL, NSURL *, NSDataWritingOptions, NSError *__autoreleasing *))orig_data_write_url_opts)(
            self, _cmd, url, options, error);
    }
    return write_data_to_guest(self, guest, options, error, ns_string(buf)) ? YES : NO;
}

// MARK: - NSString file I/O & symlink swizzles

static id __attribute__((ns_returns_retained)) string_init_from_guest(id __attribute__((ns_consumed)) self,
                                                                      const char *guest, NSStringEncoding encoding,
                                                                      bool detect_encoding, NSStringEncoding *used_out,
                                                                      NSError *__autoreleasing *error,
                                                                      NSString *display_path) {
    size_t length = 0;
    uint8_t *bytes = read_guest_bytes(guest, NSUIntegerMax, &length);
    if (bytes == nullptr) {
        set_error(error, errno, false, display_path);
        return nil;
    }
    NSData *data =
        length == 0 ? [fc.NSData data] : [fc.NSData dataWithBytesNoCopy:bytes length:length freeWhenDone:YES];
    if (length == 0) {
        guest_free(bytes);
    }
    if (!detect_encoding) {
        id result = [self initWithData:data encoding:encoding];
        if (result == nil) {
            set_cocoa_error(error, NSFileReadInapplicableStringEncodingError, display_path);
        }
        return result;
    }
    NSStringEncoding candidates[4];
    size_t count = 0;
    const uint8_t *raw = data.bytes;
    if (length >= 2 && raw[0] == 0xFF && raw[1] == 0xFE) {
        candidates[count++] = NSUTF16LittleEndianStringEncoding;
    } else if (length >= 2 && raw[0] == 0xFE && raw[1] == 0xFF) {
        candidates[count++] = NSUTF16BigEndianStringEncoding;
    }
    candidates[count++] = NSUTF8StringEncoding;
    candidates[count++] = NSMacOSRomanStringEncoding;
    candidates[count++] = NSISOLatin1StringEncoding;
    for (size_t i = 0; i < count; ++i) {
        NSString *decoded = [[fc.NSString alloc] initWithData:data encoding:candidates[i]];
        if (decoded != nil) {
            if (used_out != nullptr) {
                *used_out = candidates[i];
            }
            return [self initWithString:decoded];
        }
    }
    set_cocoa_error(error, NSFileReadInapplicableStringEncodingError, display_path);
    return nil;
}

typedef id
    __attribute__((ns_returns_retained)) (*str_init_file_enc_imp)(id __attribute__((ns_consumed)), SEL, NSString *,
                                                                  NSStringEncoding, NSError *__autoreleasing *);
static str_init_file_enc_imp orig_str_init_file_enc;

static id __attribute__((ns_returns_retained)) str_init_file_enc(id __attribute__((ns_consumed)) self, SEL _cmd,
                                                                 NSString *path, NSStringEncoding encoding,
                                                                 NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return orig_str_init_file_enc(self, _cmd, path, encoding, error);
    }
    return string_init_from_guest(self, guest, encoding, false, nullptr, error, path);
}

typedef id
    __attribute__((ns_returns_retained)) (*str_init_file_used_imp)(id __attribute__((ns_consumed)), SEL, NSString *,
                                                                   NSStringEncoding *, NSError *__autoreleasing *);
static str_init_file_used_imp orig_str_init_file_used;

static id __attribute__((ns_returns_retained)) str_init_file_used(id __attribute__((ns_consumed)) self, SEL _cmd,
                                                                  NSString *path, NSStringEncoding *used,
                                                                  NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return orig_str_init_file_used(self, _cmd, path, used, error);
    }
    return string_init_from_guest(self, guest, 0, true, used, error, path);
}

typedef id __attribute__((ns_returns_retained)) (*str_init_url_enc_imp)(id __attribute__((ns_consumed)), SEL, NSURL *,
                                                                        NSStringEncoding, NSError *__autoreleasing *);
static str_init_url_enc_imp orig_str_init_url_enc;

static id __attribute__((ns_returns_retained)) str_init_url_enc(id __attribute__((ns_consumed)) self, SEL _cmd,
                                                                NSURL *url, NSStringEncoding encoding,
                                                                NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_url(url, buf);
    if (guest == nullptr) {
        return orig_str_init_url_enc(self, _cmd, url, encoding, error);
    }
    return string_init_from_guest(self, guest, encoding, false, nullptr, error, ns_string(buf));
}

typedef id
    __attribute__((ns_returns_retained)) (*str_init_url_used_imp)(id __attribute__((ns_consumed)), SEL, NSURL *,
                                                                  NSStringEncoding *, NSError *__autoreleasing *);
static str_init_url_used_imp orig_str_init_url_used;

static id __attribute__((ns_returns_retained)) str_init_url_used(id __attribute__((ns_consumed)) self, SEL _cmd,
                                                                 NSURL *url, NSStringEncoding *used,
                                                                 NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_url(url, buf);
    if (guest == nullptr) {
        return orig_str_init_url_used(self, _cmd, url, used, error);
    }
    return string_init_from_guest(self, guest, 0, true, used, error, ns_string(buf));
}

static IMP orig_str_write_file;

static BOOL str_write_file(NSString *self, SEL _cmd, NSString *path, BOOL atomically, NSStringEncoding encoding,
                           NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return ((BOOL (*)(id, SEL, NSString *, BOOL, NSStringEncoding, NSError *__autoreleasing *))orig_str_write_file)(
            self, _cmd, path, atomically, encoding, error);
    }
    NSData *data = [self dataUsingEncoding:encoding];
    if (data == nil) {
        set_cocoa_error(error, NSFileWriteInapplicableStringEncodingError, path);
        return NO;
    }
    return write_data_to_guest(data, guest, atomically ? NSDataWritingAtomic : 0, error, path) ? YES : NO;
}

static IMP orig_str_write_url;

static BOOL str_write_url(NSString *self, SEL _cmd, NSURL *url, BOOL atomically, NSStringEncoding encoding,
                          NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_url(url, buf);
    if (guest == nullptr) {
        return ((BOOL (*)(id, SEL, NSURL *, BOOL, NSStringEncoding, NSError *__autoreleasing *))orig_str_write_url)(
            self, _cmd, url, atomically, encoding, error);
    }
    NSData *data = [self dataUsingEncoding:encoding];
    if (data == nil) {
        set_cocoa_error(error, NSFileWriteInapplicableStringEncodingError, ns_string(buf));
        return NO;
    }
    return write_data_to_guest(data, guest, atomically ? NSDataWritingAtomic : 0, error, ns_string(buf)) ? YES : NO;
}

static IMP orig_str_resolve_symlinks;

static NSString *str_resolve_symlinks(NSString *self, SEL _cmd) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(self, buf);
    if (guest == nullptr) {
        return ((NSString * (*)(id, SEL)) orig_str_resolve_symlinks)(self, _cmd);
    }
    char resolved[DARWIN_PATH_MAX];
    if (!resolve_symlinks_guest(guest, resolved)) {
        return self;
    }
    return alias_string_for_guest(resolved) ?: self;
}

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

// MARK: - NSURL swizzles

static id resource_value_for_key(const char *guest, const struct stat *lst, NSString *key) {
    char scratch[DARWIN_PATH_MAX];
    if (key_equals(key, fc.NSURLNameKey) || key_equals(key, fc.NSURLLocalizedNameKey)) {
        return ns_string(base_name(guest, scratch));
    }
    if (key_equals(key, fc.NSURLIsRegularFileKey)) {
        return [fc.NSNumber numberWithBool:S_ISREG(lst->st_mode) ? YES : NO];
    }
    if (key_equals(key, fc.NSURLIsDirectoryKey)) {
        return [fc.NSNumber numberWithBool:S_ISDIR(lst->st_mode) ? YES : NO];
    }
    if (key_equals(key, fc.NSURLIsSymbolicLinkKey) || key_equals(key, fc.NSURLIsAliasFileKey)) {
        return [fc.NSNumber numberWithBool:S_ISLNK(lst->st_mode) ? YES : NO];
    }
    if (key_equals(key, fc.NSURLIsVolumeKey)) {
        return [fc.NSNumber numberWithBool:is_volume_root(guest, lst) ? YES : NO];
    }
    if (key_equals(key, fc.NSURLIsPackageKey)) {
        bool pkg = S_ISDIR(lst->st_mode) && is_package_name(base_name(guest, scratch));
        return [fc.NSNumber numberWithBool:pkg ? YES : NO];
    }
    if (key_equals(key, fc.NSURLIsHiddenKey)) {
        const char *name = base_name(guest, scratch);
        bool hidden = (name[0] == '.' && strcmp(name, "/") != 0) || (lst->st_flags & UF_HIDDEN) != 0;
        return [fc.NSNumber numberWithBool:hidden ? YES : NO];
    }
    if (key_equals(key, fc.NSURLHasHiddenExtensionKey)) {
        return [fc.NSNumber numberWithBool:NO];
    }
    if (key_equals(key, fc.NSURLIsReadableKey)) {
        return [fc.NSNumber numberWithBool:shim_faccessat(AT_FDCWD, guest, R_OK, AT_EACCESS) == 0 ? YES : NO];
    }
    if (key_equals(key, fc.NSURLIsWritableKey)) {
        return [fc.NSNumber numberWithBool:shim_faccessat(AT_FDCWD, guest, W_OK, AT_EACCESS) == 0 ? YES : NO];
    }
    if (key_equals(key, fc.NSURLIsExecutableKey)) {
        return [fc.NSNumber numberWithBool:shim_faccessat(AT_FDCWD, guest, X_OK, AT_EACCESS) == 0 ? YES : NO];
    }
    if (key_equals(key, fc.NSURLIsUserImmutableKey)) {
        return [fc.NSNumber numberWithBool:(lst->st_flags & UF_IMMUTABLE) != 0 ? YES : NO];
    }
    if (key_equals(key, fc.NSURLIsSystemImmutableKey)) {
        return [fc.NSNumber numberWithBool:(lst->st_flags & SF_IMMUTABLE) != 0 ? YES : NO];
    }
    if (key_equals(key, fc.NSURLIsExcludedFromBackupKey)) {
        ssize_t n =
            shim_getxattr(guest, "com.apple.metadata:com_apple_backup_excludeItem", nullptr, 0, 0, XATTR_NOFOLLOW);
        return [fc.NSNumber numberWithBool:n >= 0 ? YES : NO];
    }
    if (key_equals(key, fc.NSURLFileSizeKey) || key_equals(key, fc.NSURLTotalFileSizeKey)) {
        return S_ISREG(lst->st_mode) ? [fc.NSNumber numberWithUnsignedLongLong:(unsigned long long)lst->st_size] : nil;
    }
    if (key_equals(key, fc.NSURLFileAllocatedSizeKey) || key_equals(key, fc.NSURLTotalFileAllocatedSizeKey)) {
        return S_ISREG(lst->st_mode)
                   ? [fc.NSNumber numberWithUnsignedLongLong:(unsigned long long)lst->st_blocks * 512ULL]
                   : nil;
    }
    if (key_equals(key, fc.NSURLCreationDateKey)) {
        struct timespec birth = lst->st_birthtimespec.tv_sec != 0 ? lst->st_birthtimespec : lst->st_mtimespec;
        return date_from_timespec(birth);
    }
    if (key_equals(key, fc.NSURLContentModificationDateKey)) {
        return date_from_timespec(lst->st_mtimespec);
    }
    if (key_equals(key, fc.NSURLContentAccessDateKey)) {
        return date_from_timespec(lst->st_atimespec);
    }
    if (key_equals(key, fc.NSURLAttributeModificationDateKey)) {
        return date_from_timespec(lst->st_ctimespec);
    }
    if (key_equals(key, fc.NSURLLinkCountKey)) {
        return [fc.NSNumber numberWithUnsignedLong:(unsigned long)lst->st_nlink];
    }
    if (key_equals(key, fc.NSURLParentDirectoryURLKey)) {
        char parent[DARWIN_PATH_MAX];
        return parent_path(guest, parent) ? alias_url_for_guest(parent, true) : nil;
    }
    if (key_equals(key, fc.NSURLPathKey)) {
        size_t len = strlcpy(scratch, guest, sizeof(scratch));
        if (len >= sizeof(scratch)) {
            len = sizeof(scratch) - 1;
        }
        while (len > 1 && scratch[len - 1] == '/') {
            scratch[--len] = '\0';
        }
        return alias_string_for_guest(scratch);
    }
    if (key_equals(key, fc.NSURLCanonicalPathKey)) {
        char resolved[DARWIN_PATH_MAX];
        return resolve_symlinks_guest(guest, resolved) ? alias_string_for_guest(resolved)
                                                       : alias_string_for_guest(guest);
    }
    if (key_equals(key, fc.NSURLFileResourceTypeKey)) {
        switch (lst->st_mode & S_IFMT) {
        case S_IFREG:
            return fc.NSURLFileResourceTypeRegular;
        case S_IFDIR:
            return fc.NSURLFileResourceTypeDirectory;
        case S_IFLNK:
            return fc.NSURLFileResourceTypeSymbolicLink;
        case S_IFSOCK:
            return fc.NSURLFileResourceTypeSocket;
        case S_IFCHR:
            return fc.NSURLFileResourceTypeCharacterSpecial;
        case S_IFBLK:
            return fc.NSURLFileResourceTypeBlockSpecial;
        case S_IFIFO:
            return fc.NSURLFileResourceTypeNamedPipe;
        default:
            return fc.NSURLFileResourceTypeUnknown;
        }
    }
    if (key_equals(key, fc.NSURLFileResourceIdentifierKey)) {
        uint64_t ident[2] = {(uint64_t)lst->st_dev, (uint64_t)lst->st_ino};
        return [fc.NSData dataWithBytes:ident length:sizeof(ident)];
    }
    if (key_equals(key, fc.NSURLVolumeIdentifierKey)) {
        uint64_t dev = (uint64_t)lst->st_dev;
        return [fc.NSData dataWithBytes:&dev length:sizeof(dev)];
    }
    if (key_equals(key, fc.NSURLFileProtectionKey)) {
        return fc.NSURLFileProtectionNone;
    }
    if (key_equals(key, fc.NSURLTypeIdentifierKey)) {
        return type_identifier_for_node(guest, lst);
    }
    if (key_equals(key, fc.NSURLContentTypeKey)) {
        return content_type_for_node(guest, lst);
    }
    struct statfs fs;
    if (shim_statfs(guest, &fs) == 0) {
        if (key_equals(key, fc.NSURLVolumeURLKey)) {
            return alias_url_for_guest(fs.f_mntonname[0] != '\0' ? fs.f_mntonname : "/", true);
        }
        if (key_equals(key, fc.NSURLVolumeNameKey) || key_equals(key, fc.NSURLVolumeLocalizedNameKey)) {
            return ns_string(fs.f_mntonname[0] != '\0' ? fs.f_mntonname : "/");
        }
        if (key_equals(key, fc.NSURLVolumeTotalCapacityKey)) {
            return [fc.NSNumber
                numberWithUnsignedLongLong:(unsigned long long)fs.f_blocks * (unsigned long long)fs.f_bsize];
        }
        if (key_equals(key, fc.NSURLVolumeAvailableCapacityKey)) {
            return [fc.NSNumber
                numberWithUnsignedLongLong:(unsigned long long)fs.f_bavail * (unsigned long long)fs.f_bsize];
        }
        if (key_equals(key, fc.NSURLVolumeIsReadOnlyKey)) {
            return [fc.NSNumber numberWithBool:(fs.f_flags & MNT_RDONLY) != 0 ? YES : NO];
        }
        if (key_equals(key, fc.NSURLVolumeIsLocalKey)) {
            return [fc.NSNumber numberWithBool:YES];
        }
        if (key_equals(key, fc.NSURLVolumeIsRootFileSystemKey)) {
            return [fc.NSNumber numberWithBool:strcmp(fs.f_mntonname, "/") == 0 ? YES : NO];
        }
        if (key_equals(key, fc.NSURLVolumeSupportsHardLinksKey) ||
            key_equals(key, fc.NSURLVolumeSupportsSymbolicLinksKey) ||
            key_equals(key, fc.NSURLVolumeSupportsCaseSensitiveNamesKey) ||
            key_equals(key, fc.NSURLVolumeSupportsCasePreservedNamesKey) ||
            key_equals(key, fc.NSURLVolumeSupportsExtendedSecurityKey) ||
            key_equals(key, fc.NSURLVolumeSupportsAccessPermissionsKey)) {
            return [fc.NSNumber numberWithBool:YES];
        }
    }
    return nil;
}

static bool set_resource_value(const char *guest, const struct stat *lst, NSString *key, id value,
                               NSError *__autoreleasing *error, NSString *display_path) {
    int at_flags = S_ISLNK(lst->st_mode) ? AT_SYMLINK_NOFOLLOW : 0;
    if (key_equals(key, fc.NSURLContentModificationDateKey) && value != nil) {
        struct timespec times[2] = {lst->st_atimespec, timespec_from_date(value)};
        if (shim_utimensat(AT_FDCWD, guest, times, at_flags) != 0) {
            set_error(error, errno, true, display_path);
            return false;
        }
        return true;
    }
    if (key_equals(key, fc.NSURLContentAccessDateKey) && value != nil) {
        struct timespec times[2] = {timespec_from_date(value), lst->st_mtimespec};
        if (shim_utimensat(AT_FDCWD, guest, times, at_flags) != 0) {
            set_error(error, errno, true, display_path);
            return false;
        }
        return true;
    }
    if (key_equals(key, fc.NSURLCreationDateKey) && value != nil) {
        struct attrlist list = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_CRTIME};
        struct timespec crtime = timespec_from_date(value);
        if (shim_setattrlist(guest, &list, &crtime, sizeof(crtime), S_ISLNK(lst->st_mode) ? FSOPT_NOFOLLOW : 0) != 0) {
            set_error(error, errno, true, display_path);
            return false;
        }
        return true;
    }
    if (key_equals(key, fc.NSURLIsHiddenKey) && value != nil) {
        uint32_t flags =
            [(NSNumber *)value boolValue] ? (lst->st_flags | UF_HIDDEN) : (lst->st_flags & ~(uint32_t)UF_HIDDEN);
        if (shim_fchflagsat(AT_FDCWD, guest, flags, at_flags) != 0) {
            set_error(error, errno, true, display_path);
            return false;
        }
        return true;
    }
    if (key_equals(key, fc.NSURLIsUserImmutableKey) && value != nil) {
        uint32_t flags =
            [(NSNumber *)value boolValue] ? (lst->st_flags | UF_IMMUTABLE) : (lst->st_flags & ~(uint32_t)UF_IMMUTABLE);
        if (shim_fchflagsat(AT_FDCWD, guest, flags, at_flags) != 0) {
            set_error(error, errno, true, display_path);
            return false;
        }
        return true;
    }
    if (key_equals(key, fc.NSURLIsExcludedFromBackupKey) && value != nil) {
        static const char xname[] = "com.apple.metadata:com_apple_backup_excludeItem";
        if ([(NSNumber *)value boolValue]) {
            static const char marker[] = "com.apple.backupd";
            if (shim_setxattr(guest, xname, marker, sizeof(marker), 0, XATTR_NOFOLLOW) != 0) {
                set_error(error, errno, true, display_path);
                return false;
            }
        } else if (shim_removexattr(guest, xname, XATTR_NOFOLLOW) != 0 && errno != ENOATTR) {
            set_error(error, errno, true, display_path);
            return false;
        }
        return true;
    }
    if (key_equals(key, fc.NSURLNameKey) && value != nil) {
        char parent[DARWIN_PATH_MAX], new_name[NAME_MAX + 1], target[DARWIN_PATH_MAX];
        if (!parent_path(guest, parent) ||
            ![(NSString *)value getFileSystemRepresentation:new_name maxLength:sizeof(new_name)] ||
            !join_path(parent, new_name, target)) {
            set_error(error, EINVAL, true, display_path);
            return false;
        }
        if (shim_renameatx_np(AT_FDCWD, guest, AT_FDCWD, target, 0) != 0) {
            set_error(error, errno, true, display_path);
            return false;
        }
        return true;
    }
    if (key_equals(key, fc.NSURLFileProtectionKey)) {
        return true;
    }
    return true;
}

static IMP orig_url_reachable;

static BOOL url_reachable(NSURL *self, SEL _cmd, NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_url(self, buf);
    if (guest == nullptr) {
        NSError *orig_err = nil;
        BOOL ok = ((BOOL (*)(id, SEL, NSError *__autoreleasing *))orig_url_reachable)(
            self, _cmd, error != nullptr ? &orig_err : nullptr);
        if (ok) {
            return YES;
        }
        struct stat lst;
        if (vfs_ready() && self.isFileURL && [self getFileSystemRepresentation:buf maxLength:sizeof(buf)] &&
            buf[0] == '/' && shim_lstat(buf, &lst) == 0) {
            return YES;
        }
        if (error != nullptr) {
            *error = orig_err;
        }
        return NO;
    }
    struct stat lst;
    if (shim_lstat(guest, &lst) != 0) {
        set_error(error, errno, false, ns_string(buf));
        return NO;
    }
    return YES;
}

static id remap_host_type_value(NSURL *url, NSString *key, id value) {
    if (!vfs_ready() || url == nil || !url.isFileURL || value == nil) {
        return value;
    }
    bool want_uti = key_equals(key, fc.NSURLTypeIdentifierKey);
    bool want_content = !want_uti && key_equals(key, fc.NSURLContentTypeKey);
    if (!want_uti && !want_content) {
        return value;
    }
    char buf[PATH_MAX];
    if (![url getFileSystemRepresentation:buf maxLength:sizeof(buf)] || buf[0] != '/') {
        return value;
    }
    struct stat lst;
    if ((lstat)(buf, &lst) != 0) {
        return value;
    }
    if (S_ISREG(lst.st_mode)) {
        bool is_dynamic = want_uti ? ([value isKindOfClass:fc.NSString] &&
                                      strncmp([(NSString *)value UTF8String] ?: "", "dyn.", 4) == 0)
                                   : ([value respondsToSelector:@selector(isDynamic)] && [(UTType *)value isDynamic]);
        if (!is_dynamic) {
            return value;
        }
        char scratch[DARWIN_PATH_MAX];
        const char *name = base_name(buf, scratch);
        const char *dot = strrchr(name, '.');
        if (dot == nullptr || dot == name || dot[1] == '\0') {
            return value;
        }
        const char *ext = dot + 1;
        for (size_t i = 0; i < sizeof(known_file_types) / sizeof(*known_file_types); ++i) {
            if (strcasecmp(ext, known_file_types[i].extension) == 0) {
                NSString *uti = ns_string(known_file_types[i].uti);
                if (want_uti) {
                    return uti;
                }
                Class ut = uttype_class();
                UTType *mapped = ut != Nil ? [ut typeWithIdentifier:uti] : nil;
                return mapped ?: value;
            }
        }
        return value;
    }
    if (S_ISDIR(lst.st_mode)) {
        NSString *cur_id =
            want_uti ? ([value isKindOfClass:fc.NSString] ? (NSString *)value : nil)
                     : ([value respondsToSelector:@selector(identifier)] ? [(UTType *)value identifier] : nil);
        const char *raw = cur_id != nil ? cur_id.UTF8String : nullptr;
        if (raw == nullptr || (strncmp(raw, "dyn.", 4) != 0 && strcmp(raw, "public.folder") != 0 &&
                               strcmp(raw, "public.directory") != 0 && strcmp(raw, "com.apple.package") != 0)) {
            return value;
        }
        char scratch[DARWIN_PATH_MAX];
        NSString *pkg = package_type_for_name(base_name(buf, scratch));
        if (pkg == nil) {
            return value;
        }
        if (want_uti) {
            return pkg;
        }
        Class ut = uttype_class();
        UTType *mapped = ut != Nil ? [ut typeWithIdentifier:pkg] : nil;
        return mapped ?: value;
    }
    return value;
}

static IMP orig_url_get_resource;

static BOOL url_get_resource(NSURL *self, SEL _cmd, id __autoreleasing *value, NSString *key,
                             NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_url(self, buf);
    if (guest == nullptr) {
        NSError *orig_err = nil;
        BOOL ok =
            ((BOOL (*)(id, SEL, id __autoreleasing *, NSString *, NSError *__autoreleasing *))orig_url_get_resource)(
                self, _cmd, value, key, error != nullptr ? &orig_err : nullptr);
        if (ok) {
            if (value != nullptr && *value != nil) {
                *value = remap_host_type_value(self, key, *value);
            }
            return YES;
        }
        struct stat lst;
        if (vfs_ready() && self.isFileURL && [self getFileSystemRepresentation:buf maxLength:sizeof(buf)] &&
            buf[0] == '/' && shim_lstat(buf, &lst) == 0) {
            id result = resource_value_for_key(buf, &lst, key);
            if (value != nullptr) {
                *value = result;
            }
            return YES;
        }
        if (error != nullptr) {
            *error = orig_err;
        }
        return NO;
    }
    struct stat lst;
    if (shim_lstat(guest, &lst) != 0) {
        if (value != nullptr) {
            *value = nil;
        }
        set_error(error, errno, false, ns_string(buf));
        return NO;
    }
    id result = resource_value_for_key(guest, &lst, key);
    if (value != nullptr) {
        *value = result;
    }
    return YES;
}

static IMP orig_url_resource_values;

static NSDictionary *url_resource_values(NSURL *self, SEL _cmd, NSArray *keys, NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_url(self, buf);
    if (guest == nullptr) {
        NSError *orig_err = nil;
        NSDictionary *orig_vals =
            ((NSDictionary * (*)(id, SEL, NSArray *, NSError * __autoreleasing *))
                 orig_url_resource_values)(self, _cmd, keys, error != nullptr ? &orig_err : nullptr);
        if (orig_vals != nil) {
            NSMutableDictionary *mapped = nil;
            for (NSString *key in orig_vals) {
                id val = orig_vals[key];
                id replacement = remap_host_type_value(self, key, val);
                if (replacement != val) {
                    if (mapped == nil) {
                        mapped = [orig_vals mutableCopy];
                    }
                    mapped[key] = replacement;
                }
            }
            return mapped ?: orig_vals;
        }
        struct stat lst;
        if (vfs_ready() && self.isFileURL && [self getFileSystemRepresentation:buf maxLength:sizeof(buf)] &&
            buf[0] == '/' && shim_lstat(buf, &lst) == 0) {
            NSMutableDictionary *dict = [fc.NSMutableDictionary dictionary];
            for (NSString *key in keys) {
                id val = resource_value_for_key(buf, &lst, key);
                if (val != nil) {
                    dict[key] = val;
                }
            }
            return dict;
        }
        if (error != nullptr) {
            *error = orig_err;
        }
        return nil;
    }
    struct stat lst;
    if (shim_lstat(guest, &lst) != 0) {
        set_error(error, errno, false, ns_string(buf));
        return nil;
    }
    NSMutableDictionary *dict = [fc.NSMutableDictionary dictionary];
    for (NSString *key in keys) {
        id val = resource_value_for_key(guest, &lst, key);
        if (val != nil) {
            dict[key] = val;
        }
    }
    return dict;
}

static IMP orig_url_set_resource_value;

static BOOL url_set_resource_value(NSURL *self, SEL _cmd, id value, NSString *key, NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_url(self, buf);
    if (guest == nullptr) {
        return ((BOOL (*)(id, SEL, id, NSString *, NSError *__autoreleasing *))orig_url_set_resource_value)(
            self, _cmd, value, key, error);
    }
    struct stat lst;
    if (shim_lstat(guest, &lst) != 0) {
        set_error(error, errno, true, ns_string(buf));
        return NO;
    }
    return set_resource_value(guest, &lst, key, value, error, ns_string(buf)) ? YES : NO;
}

static IMP orig_url_set_resource_values;

static BOOL url_set_resource_values(NSURL *self, SEL _cmd, NSDictionary *keyedValues, NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_url(self, buf);
    if (guest == nullptr) {
        return ((BOOL (*)(id, SEL, NSDictionary *, NSError *__autoreleasing *))orig_url_set_resource_values)(
            self, _cmd, keyedValues, error);
    }
    NSString *display = ns_string(buf);
    for (NSString *key in keyedValues) {
        struct stat lst;
        if (shim_lstat(guest, &lst) != 0) {
            set_error(error, errno, true, display);
            return NO;
        }
        if (!set_resource_value(guest, &lst, key, keyedValues[key], error, display)) {
            return NO;
        }
    }
    return YES;
}

static IMP orig_url_resolve_symlinks;

static NSURL *url_resolve_symlinks(NSURL *self, SEL _cmd) {
    char buf[PATH_MAX];
    const char *guest = alias_from_url(self, buf);
    if (guest == nullptr) {
        return ((NSURL * (*)(id, SEL)) orig_url_resolve_symlinks)(self, _cmd);
    }
    char resolved[DARWIN_PATH_MAX];
    if (!resolve_symlinks_guest(guest, resolved)) {
        return self;
    }
    struct stat st;
    bool is_dir = shim_stat(resolved, &st) == 0 ? S_ISDIR(st.st_mode) : self.hasDirectoryPath;
    return alias_url_for_guest(resolved, is_dir) ?: self;
}

// MARK: - NSURL bookmark & security-scoped swizzles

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
    if (keys != nil && keys.count > 0 && fc.NSPropertyListSerialization != Nil) {
        NSMutableDictionary *props = [fc.NSMutableDictionary dictionary];
        for (NSString *key in keys) {
            if (key_equals(key, fc.NSURLPathKey)) {
                continue;
            }
            if (key_equals(key, fc.NSURLCanonicalPathKey)) {
                char canonical[DARWIN_PATH_MAX];
                props[key] = ns_string(resolve_symlinks_guest(guest, canonical) ? canonical : guest);
                continue;
            }
            id val = resource_value_for_key(guest, lst, key);
            if (val != nil && [fc.NSPropertyListSerialization propertyList:val
                                                          isValidForFormat:NSPropertyListBinaryFormat_v1_0]) {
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
            set_error(error, errno, false, self.path);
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
        set_cocoa_error(error, NSFileReadCorruptFileError, nil);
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
        set_error(error, ENOENT, false, alias_string_for_guest(resolved_guest));
        return nil;
    }
    if (isStale != nullptr) {
        *isStale = stale ? YES : NO;
    }
    bool is_dir = S_ISDIR(st.st_mode) || (S_ISLNK(st.st_mode) && (hdr.flags & BOOKMARK_FLAG_IS_DIR) != 0);
    char host[PATH_MAX];
    if (!darwin_guest_path_alias(resolved_guest, host)) {
        set_error(error, ENAMETOOLONG, false, nil);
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
    if (props_data != nil && fc.NSPropertyListSerialization != Nil) {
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
    char buf[PATH_MAX];
    const char *guest = alias_from_url(bookmarkFileURL, buf);
    if (guest == nullptr) {
        return ((BOOL (*)(Class, SEL, NSData *, NSURL *, NSURLBookmarkFileCreationOptions,
                          NSError *__autoreleasing *))orig_url_write_bookmark)(self, _cmd, bookmarkData,
                                                                               bookmarkFileURL, options, error);
    }
    return write_data_to_guest(bookmarkData, guest, NSDataWritingAtomic, error, ns_string(buf)) ? YES : NO;
}

static IMP orig_url_bookmark_contents;

static NSData *url_bookmark_contents(Class self, SEL _cmd, NSURL *bookmarkFileURL, NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_url(bookmarkFileURL, buf);
    if (guest == nullptr) {
        return ((NSData * (*)(Class, SEL, NSURL *, NSError * __autoreleasing *))
                    orig_url_bookmark_contents)(self, _cmd, bookmarkFileURL, error);
    }
    size_t length = 0;
    uint8_t *bytes = read_guest_bytes(guest, NSUIntegerMax, &length);
    if (bytes == nullptr) {
        set_error(error, errno, false, ns_string(buf));
        return nil;
    }
    if (length == 0) {
        guest_free(bytes);
        set_cocoa_error(error, NSFileReadCorruptFileError, ns_string(buf));
        return nil;
    }
    return [fc.NSData dataWithBytesNoCopy:bytes length:length freeWhenDone:YES];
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

// MARK: - NSFileHandle swizzles

static NSFileHandle *open_file_handle(Class cls, const char *guest, int flags, NSError *__autoreleasing *error,
                                      NSString *display_path) {
    int fd = shim_open(guest, flags | O_CLOEXEC, 0);
    if (fd < 0) {
        set_error(error, errno, (flags & O_ACCMODE) != O_RDONLY, display_path);
        return nil;
    }
    struct stat st;
    if (darwin_vfd_is_virtual(fd) && darwin_vfd_fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
        darwin_vfd_use_host(fd);
    }
    return [[cls alloc] initWithFileDescriptor:fd closeOnDealloc:YES];
}

static IMP orig_fh_read_path;

static NSFileHandle *fh_read_path(Class self, SEL _cmd, NSString *path) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return ((NSFileHandle * (*)(Class, SEL, NSString *)) orig_fh_read_path)(self, _cmd, path);
    }
    return open_file_handle(self, guest, O_RDONLY, nullptr, path);
}

static IMP orig_fh_write_path;

static NSFileHandle *fh_write_path(Class self, SEL _cmd, NSString *path) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return ((NSFileHandle * (*)(Class, SEL, NSString *)) orig_fh_write_path)(self, _cmd, path);
    }
    return open_file_handle(self, guest, O_WRONLY, nullptr, path);
}

static IMP orig_fh_update_path;

static NSFileHandle *fh_update_path(Class self, SEL _cmd, NSString *path) {
    char buf[PATH_MAX];
    const char *guest = alias_from_path(path, buf);
    if (guest == nullptr) {
        return ((NSFileHandle * (*)(Class, SEL, NSString *)) orig_fh_update_path)(self, _cmd, path);
    }
    return open_file_handle(self, guest, O_RDWR, nullptr, path);
}

static IMP orig_fh_read_url;

static NSFileHandle *fh_read_url(Class self, SEL _cmd, NSURL *url, NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_url(url, buf);
    if (guest == nullptr) {
        return ((NSFileHandle * (*)(Class, SEL, NSURL *, NSError * __autoreleasing *)) orig_fh_read_url)(self, _cmd,
                                                                                                         url, error);
    }
    return open_file_handle(self, guest, O_RDONLY, error, ns_string(buf));
}

static IMP orig_fh_write_url;

static NSFileHandle *fh_write_url(Class self, SEL _cmd, NSURL *url, NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_url(url, buf);
    if (guest == nullptr) {
        return ((NSFileHandle * (*)(Class, SEL, NSURL *, NSError * __autoreleasing *)) orig_fh_write_url)(self, _cmd,
                                                                                                          url, error);
    }
    return open_file_handle(self, guest, O_WRONLY, error, ns_string(buf));
}

static IMP orig_fh_update_url;

static NSFileHandle *fh_update_url(Class self, SEL _cmd, NSURL *url, NSError *__autoreleasing *error) {
    char buf[PATH_MAX];
    const char *guest = alias_from_url(url, buf);
    if (guest == nullptr) {
        return ((NSFileHandle * (*)(Class, SEL, NSURL *, NSError * __autoreleasing *)) orig_fh_update_url)(self, _cmd,
                                                                                                           url, error);
    }
    return open_file_handle(self, guest, O_RDWR, error, ns_string(buf));
}

// MARK: - Installation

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

static void register_enumerator_class(void) {
    Class existing = objc_lookUpClass("_SwiptermDirectoryEnumerator");
    if (existing != Nil) {
        fc.SwiptermDirectoryEnumerator = existing;
        Ivar ivar = class_getInstanceVariable(existing, "_swipterm_state");
        fc.enum_state_offset = ivar_getOffset(ivar);
        return;
    }
    Class cls = objc_allocateClassPair(fc.NSDirectoryEnumerator, "_SwiptermDirectoryEnumerator", 0);
    class_addIvar(cls, "_swipterm_state", sizeof(void *), (uint8_t)__builtin_ctz((unsigned)sizeof(void *)), "^v");
    class_addMethod(cls, @selector(nextObject), (IMP)enum_next_object, "@@:");
    class_addMethod(cls, @selector(skipDescendants), (IMP)enum_skip_descendants, "v@:");
    class_addMethod(cls, sel_registerName("skipDescendents"), (IMP)enum_skip_descendants, "v@:");
    class_addMethod(cls, @selector(level), (IMP)enum_level, "Q@:");
    class_addMethod(cls, @selector(isEnumeratingDirectoryPostOrder), (IMP)enum_is_post_order, "B@:");
    class_addMethod(cls, @selector(fileAttributes), (IMP)enum_file_attributes, "@@:");
    class_addMethod(cls, @selector(directoryAttributes), (IMP)enum_directory_attributes, "@@:");
    class_addMethod(cls, sel_registerName("dealloc"), (IMP)enum_dealloc, "v@:");
    objc_registerClassPair(cls);
    fc.SwiptermDirectoryEnumerator = cls;
    fc.enum_state_offset = ivar_getOffset(class_getInstanceVariable(cls, "_swipterm_state"));
}

static void load_foundation_symbols(void) {
    fc.NSFileManager = objc_lookUpClass("NSFileManager");
    fc.NSData = objc_lookUpClass("NSData");
    fc.NSMutableData = objc_lookUpClass("NSMutableData");
    fc.NSURL = objc_lookUpClass("NSURL");
    fc.NSString = objc_lookUpClass("NSString");
    fc.NSMutableArray = objc_lookUpClass("NSMutableArray");
    fc.NSDictionary = objc_lookUpClass("NSDictionary");
    fc.NSMutableDictionary = objc_lookUpClass("NSMutableDictionary");
    fc.NSNumber = objc_lookUpClass("NSNumber");
    fc.NSDate = objc_lookUpClass("NSDate");
    fc.NSError = objc_lookUpClass("NSError");
    fc.NSFileHandle = objc_lookUpClass("NSFileHandle");
    fc.NSPropertyListSerialization = objc_lookUpClass("NSPropertyListSerialization");
    fc.NSDirectoryEnumerator = objc_lookUpClass("NSDirectoryEnumerator");

#define LOAD_CONST(name) fc.name = load_constant(#name)
    LOAD_CONST(NSCocoaErrorDomain);
    LOAD_CONST(NSPOSIXErrorDomain);
    LOAD_CONST(NSUnderlyingErrorKey);
    LOAD_CONST(NSFilePathErrorKey);

    LOAD_CONST(NSFileType);
    LOAD_CONST(NSFileTypeRegular);
    LOAD_CONST(NSFileTypeDirectory);
    LOAD_CONST(NSFileTypeSymbolicLink);
    LOAD_CONST(NSFileTypeSocket);
    LOAD_CONST(NSFileTypeCharacterSpecial);
    LOAD_CONST(NSFileTypeBlockSpecial);
    LOAD_CONST(NSFileTypeUnknown);
    LOAD_CONST(NSFileSize);
    LOAD_CONST(NSFileModificationDate);
    LOAD_CONST(NSFileCreationDate);
    LOAD_CONST(NSFilePosixPermissions);
    LOAD_CONST(NSFileOwnerAccountID);
    LOAD_CONST(NSFileGroupOwnerAccountID);
    LOAD_CONST(NSFileOwnerAccountName);
    LOAD_CONST(NSFileGroupOwnerAccountName);
    LOAD_CONST(NSFileReferenceCount);
    LOAD_CONST(NSFileSystemNumber);
    LOAD_CONST(NSFileSystemFileNumber);
    LOAD_CONST(NSFileImmutable);
    LOAD_CONST(NSFileAppendOnly);
    LOAD_CONST(NSFileExtensionHidden);
    LOAD_CONST(NSFileSystemSize);
    LOAD_CONST(NSFileSystemFreeSize);
    LOAD_CONST(NSFileSystemNodes);
    LOAD_CONST(NSFileSystemFreeNodes);

    LOAD_CONST(NSURLNameKey);
    LOAD_CONST(NSURLLocalizedNameKey);
    LOAD_CONST(NSURLIsRegularFileKey);
    LOAD_CONST(NSURLIsDirectoryKey);
    LOAD_CONST(NSURLIsSymbolicLinkKey);
    LOAD_CONST(NSURLIsAliasFileKey);
    LOAD_CONST(NSURLIsVolumeKey);
    LOAD_CONST(NSURLIsPackageKey);
    LOAD_CONST(NSURLIsHiddenKey);
    LOAD_CONST(NSURLHasHiddenExtensionKey);
    LOAD_CONST(NSURLIsReadableKey);
    LOAD_CONST(NSURLIsWritableKey);
    LOAD_CONST(NSURLIsExecutableKey);
    LOAD_CONST(NSURLIsUserImmutableKey);
    LOAD_CONST(NSURLIsSystemImmutableKey);
    LOAD_CONST(NSURLIsExcludedFromBackupKey);
    LOAD_CONST(NSURLFileSizeKey);
    LOAD_CONST(NSURLTotalFileSizeKey);
    LOAD_CONST(NSURLFileAllocatedSizeKey);
    LOAD_CONST(NSURLTotalFileAllocatedSizeKey);
    LOAD_CONST(NSURLCreationDateKey);
    LOAD_CONST(NSURLContentModificationDateKey);
    LOAD_CONST(NSURLContentAccessDateKey);
    LOAD_CONST(NSURLAttributeModificationDateKey);
    LOAD_CONST(NSURLLinkCountKey);
    LOAD_CONST(NSURLParentDirectoryURLKey);
    LOAD_CONST(NSURLPathKey);
    LOAD_CONST(NSURLCanonicalPathKey);
    LOAD_CONST(NSURLFileResourceTypeKey);
    LOAD_CONST(NSURLFileResourceTypeRegular);
    LOAD_CONST(NSURLFileResourceTypeDirectory);
    LOAD_CONST(NSURLFileResourceTypeSymbolicLink);
    LOAD_CONST(NSURLFileResourceTypeSocket);
    LOAD_CONST(NSURLFileResourceTypeCharacterSpecial);
    LOAD_CONST(NSURLFileResourceTypeBlockSpecial);
    LOAD_CONST(NSURLFileResourceTypeNamedPipe);
    LOAD_CONST(NSURLFileResourceTypeUnknown);
    LOAD_CONST(NSURLFileResourceIdentifierKey);
    LOAD_CONST(NSURLVolumeIdentifierKey);
    LOAD_CONST(NSURLVolumeURLKey);
    LOAD_CONST(NSURLVolumeNameKey);
    LOAD_CONST(NSURLVolumeLocalizedNameKey);
    LOAD_CONST(NSURLVolumeTotalCapacityKey);
    LOAD_CONST(NSURLVolumeAvailableCapacityKey);
    LOAD_CONST(NSURLVolumeIsReadOnlyKey);
    LOAD_CONST(NSURLVolumeIsLocalKey);
    LOAD_CONST(NSURLVolumeIsRootFileSystemKey);
    LOAD_CONST(NSURLVolumeSupportsHardLinksKey);
    LOAD_CONST(NSURLVolumeSupportsSymbolicLinksKey);
    LOAD_CONST(NSURLVolumeSupportsCaseSensitiveNamesKey);
    LOAD_CONST(NSURLVolumeSupportsCasePreservedNamesKey);
    LOAD_CONST(NSURLVolumeSupportsExtendedSecurityKey);
    LOAD_CONST(NSURLVolumeSupportsAccessPermissionsKey);
    LOAD_CONST(NSURLFileProtectionKey);
    LOAD_CONST(NSURLFileProtectionNone);
    LOAD_CONST(NSURLTypeIdentifierKey);
    LOAD_CONST(NSURLContentTypeKey);
#undef LOAD_CONST
}

static void install_all(void) {
    load_foundation_symbols();
    register_enumerator_class();

    Class fm = fc.NSFileManager;
    swizzle(fm, @selector(createDirectoryAtPath:withIntermediateDirectories:attributes:error:), (IMP)fm_create_dir_path,
            &orig_fm_create_dir_path, false);
    swizzle(fm, @selector(createDirectoryAtURL:withIntermediateDirectories:attributes:error:), (IMP)fm_create_dir_url,
            &orig_fm_create_dir_url, false);
    swizzle(fm, @selector(createSymbolicLinkAtPath:withDestinationPath:error:), (IMP)fm_create_symlink_path,
            &orig_fm_create_symlink_path, false);
    swizzle(fm, @selector(createSymbolicLinkAtURL:withDestinationURL:error:), (IMP)fm_create_symlink_url,
            &orig_fm_create_symlink_url, false);
    swizzle(fm, @selector(destinationOfSymbolicLinkAtPath:error:), (IMP)fm_dest_symlink, &orig_fm_dest_symlink, false);
    swizzle(fm, @selector(createFileAtPath:contents:attributes:), (IMP)fm_create_file, &orig_fm_create_file, false);
    swizzle(fm, @selector(removeItemAtPath:error:), (IMP)fm_remove_path, &orig_fm_remove_path, false);
    swizzle(fm, @selector(removeItemAtURL:error:), (IMP)fm_remove_url, &orig_fm_remove_url, false);
    swizzle(fm, @selector(moveItemAtPath:toPath:error:), (IMP)fm_move_path, &orig_fm_move_path, false);
    swizzle(fm, @selector(moveItemAtURL:toURL:error:), (IMP)fm_move_url, &orig_fm_move_url, false);
    swizzle(fm, @selector(copyItemAtPath:toPath:error:), (IMP)fm_copy_path, &orig_fm_copy_path, false);
    swizzle(fm, @selector(copyItemAtURL:toURL:error:), (IMP)fm_copy_url, &orig_fm_copy_url, false);
    swizzle(fm, @selector(linkItemAtPath:toPath:error:), (IMP)fm_link_path, &orig_fm_link_path, false);
    swizzle(fm, @selector(linkItemAtURL:toURL:error:), (IMP)fm_link_url, &orig_fm_link_url, false);
    swizzle(fm, @selector(contentsOfDirectoryAtPath:error:), (IMP)fm_contents_dir_path, &orig_fm_contents_dir_path,
            false);
    swizzle(fm, @selector(contentsOfDirectoryAtURL:includingPropertiesForKeys:options:error:), (IMP)fm_contents_dir_url,
            &orig_fm_contents_dir_url, false);
    swizzle(fm, @selector(enumeratorAtPath:), (IMP)fm_enum_path, &orig_fm_enum_path, false);
    swizzle(fm, @selector(enumeratorAtURL:includingPropertiesForKeys:options:errorHandler:), (IMP)fm_enum_url,
            &orig_fm_enum_url, false);
    swizzle(fm, @selector(subpathsOfDirectoryAtPath:error:), (IMP)fm_subpaths_dir, &orig_fm_subpaths_dir, false);
    swizzle(fm, @selector(subpathsAtPath:), (IMP)fm_subpaths, &orig_fm_subpaths, false);
    swizzle(fm, @selector(attributesOfItemAtPath:error:), (IMP)fm_attrs, &orig_fm_attrs, false);
    swizzle(fm, @selector(setAttributes:ofItemAtPath:error:), (IMP)fm_set_attrs, &orig_fm_set_attrs, false);
    swizzle(fm, @selector(attributesOfFileSystemForPath:error:), (IMP)fm_fs_attrs, &orig_fm_fs_attrs, false);
    swizzle(fm, @selector(fileExistsAtPath:), (IMP)fm_exists, &orig_fm_exists, false);
    swizzle(fm, @selector(fileExistsAtPath:isDirectory:), (IMP)fm_exists_is_dir, &orig_fm_exists_is_dir, false);
    swizzle(fm, @selector(isReadableFileAtPath:), (IMP)fm_is_readable, &orig_fm_is_readable, false);
    swizzle(fm, @selector(isWritableFileAtPath:), (IMP)fm_is_writable, &orig_fm_is_writable, false);
    swizzle(fm, @selector(isExecutableFileAtPath:), (IMP)fm_is_executable, &orig_fm_is_executable, false);
    swizzle(fm, @selector(isDeletableFileAtPath:), (IMP)fm_is_deletable, &orig_fm_is_deletable, false);
    swizzle(fm, @selector(contentsAtPath:), (IMP)fm_contents, &orig_fm_contents, false);
    swizzle(fm, @selector(contentsEqualAtPath:andPath:), (IMP)fm_contents_equal, &orig_fm_contents_equal, false);
    swizzle(fm, @selector(replaceItemAtURL:withItemAtURL:backupItemName:options:resultingItemURL:error:),
            (IMP)fm_replace_url, &orig_fm_replace_url, false);
    swizzle(fm, @selector(currentDirectoryPath), (IMP)fm_cwd, &orig_fm_cwd, false);
    swizzle(fm, @selector(changeCurrentDirectoryPath:), (IMP)fm_chdir, &orig_fm_chdir, false);

    Class data = fc.NSData;
    swizzle(data, sel_registerName("initWithContentsOfFile:options:maxLength:error:"), (IMP)data_init_file_max,
            (IMP *)&orig_data_init_file_max, false);
    swizzle(data, @selector(initWithContentsOfFile:options:error:), (IMP)data_init_file_opts,
            (IMP *)&orig_data_init_file_opts, false);
    swizzle(data, @selector(initWithContentsOfFile:), (IMP)data_init_file, (IMP *)&orig_data_init_file, false);
    swizzle(data, sel_registerName("initWithContentsOfMappedFile:"), (IMP)data_init_mapped,
            (IMP *)&orig_data_init_mapped, false);
    swizzle(data, sel_registerName("initWithContentsOfMappedFile:error:"), (IMP)data_init_mapped_err,
            (IMP *)&orig_data_init_mapped_err, false);
    swizzle(data, @selector(initWithContentsOfURL:options:error:), (IMP)data_init_url_opts,
            (IMP *)&orig_data_init_url_opts, false);
    swizzle(data, @selector(initWithContentsOfURL:), (IMP)data_init_url, (IMP *)&orig_data_init_url, false);
    swizzle(data, @selector(writeToFile:atomically:), (IMP)data_write_file_atom, &orig_data_write_file_atom, false);
    swizzle(data, @selector(writeToFile:options:error:), (IMP)data_write_file_opts, &orig_data_write_file_opts, false);
    swizzle(data, @selector(writeToURL:atomically:), (IMP)data_write_url_atom, &orig_data_write_url_atom, false);
    swizzle(data, @selector(writeToURL:options:error:), (IMP)data_write_url_opts, &orig_data_write_url_opts, false);

    Class str = fc.NSString;
    swizzle(str, @selector(initWithContentsOfFile:encoding:error:), (IMP)str_init_file_enc,
            (IMP *)&orig_str_init_file_enc, false);
    swizzle(str, @selector(initWithContentsOfFile:usedEncoding:error:), (IMP)str_init_file_used,
            (IMP *)&orig_str_init_file_used, false);
    swizzle(str, @selector(initWithContentsOfURL:encoding:error:), (IMP)str_init_url_enc, (IMP *)&orig_str_init_url_enc,
            false);
    swizzle(str, @selector(initWithContentsOfURL:usedEncoding:error:), (IMP)str_init_url_used,
            (IMP *)&orig_str_init_url_used, false);
    swizzle(str, @selector(writeToFile:atomically:encoding:error:), (IMP)str_write_file, &orig_str_write_file, false);
    swizzle(str, @selector(writeToURL:atomically:encoding:error:), (IMP)str_write_url, &orig_str_write_url, false);
    swizzle(str, @selector(stringByResolvingSymlinksInPath), (IMP)str_resolve_symlinks, &orig_str_resolve_symlinks,
            false);
    swizzle(objc_lookUpClass("NSPathStore2"), @selector(stringByResolvingSymlinksInPath),
            (IMP)pathstore_resolve_symlinks, &orig_pathstore_resolve_symlinks, false);

    Class url = fc.NSURL;
    swizzle(url, @selector(checkResourceIsReachableAndReturnError:), (IMP)url_reachable, &orig_url_reachable, false);
    swizzle(url, @selector(getResourceValue:forKey:error:), (IMP)url_get_resource, &orig_url_get_resource, false);
    swizzle(url, @selector(resourceValuesForKeys:error:), (IMP)url_resource_values, &orig_url_resource_values, false);
    swizzle(url, @selector(setResourceValue:forKey:error:), (IMP)url_set_resource_value, &orig_url_set_resource_value,
            false);
    swizzle(url, @selector(setResourceValues:error:), (IMP)url_set_resource_values, &orig_url_set_resource_values,
            false);
    swizzle(url, @selector(URLByResolvingSymlinksInPath), (IMP)url_resolve_symlinks, &orig_url_resolve_symlinks, false);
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

    Class fh = fc.NSFileHandle;
    swizzle(fh, @selector(fileHandleForReadingAtPath:), (IMP)fh_read_path, &orig_fh_read_path, true);
    swizzle(fh, @selector(fileHandleForWritingAtPath:), (IMP)fh_write_path, &orig_fh_write_path, true);
    swizzle(fh, @selector(fileHandleForUpdatingAtPath:), (IMP)fh_update_path, &orig_fh_update_path, true);
    swizzle(fh, @selector(fileHandleForReadingFromURL:error:), (IMP)fh_read_url, &orig_fh_read_url, true);
    swizzle(fh, @selector(fileHandleForWritingToURL:error:), (IMP)fh_write_url, &orig_fh_write_url, true);
    swizzle(fh, @selector(fileHandleForUpdatingURL:error:), (IMP)fh_update_url, &orig_fh_update_url, true);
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
