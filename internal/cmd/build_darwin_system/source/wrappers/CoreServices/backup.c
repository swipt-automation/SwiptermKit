#include <CoreServices/CoreServices.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>

#include "swipterm.h"

static OSStatus backup_path(CFURLRef item, char guest[PATH_MAX], size_t *root_length) {
    CFStringRef scheme = CFURLCopyScheme(item);
    if (scheme == nullptr) {
        return paramErr;
    }
    bool file = CFStringCompare(scheme, CFSTR("file"), kCFCompareCaseInsensitive) == kCFCompareEqualTo;
    CFRelease(scheme);
    char path[PATH_MAX];
    if (!file || !CFURLGetFileSystemRepresentation(item, true, (UInt8 *)path, sizeof(path))) {
        return paramErr;
    }
    struct statfs volume;
    if (realpath(path, guest) == nullptr || statfs(guest, &volume) != 0) {
        return errno == ENOENT || errno == ENOTDIR ? fnfErr : permErr;
    }
    // The container marks external mounts MNT_NOSUID, including writable ones.
    if ((volume.f_flags & (MNT_RDONLY | MNT_NOSUID)) != 0) {
        return wrPermErr;
    }
    if (root_length != nullptr) {
        *root_length = strlen(volume.f_mntonname);
    }
    return noErr;
}

SWIPTERM_EXPORT OSStatus CSBackupSetItemExcluded(CFURLRef item, Boolean exclude, Boolean exclude_by_path) {
    if (exclude_by_path) {
        return errFSOperationNotSupported;
    }
    char guest[PATH_MAX];
    OSStatus status = backup_path(item, guest, nullptr);
    if (status != noErr) {
        return status;
    }
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(nullptr, (const UInt8 *)guest, (CFIndex)strlen(guest),
                                                           CFURLHasDirectoryPath(item));
    if (url == nullptr) {
        return ioErr;
    }
    Boolean ok = CFURLSetResourcePropertyForKey(url, kCFURLIsExcludedFromBackupKey,
                                               exclude ? kCFBooleanTrue : kCFBooleanFalse, nullptr);
    CFRelease(url);
    return ok ? noErr : ioErr;
}

SWIPTERM_EXPORT Boolean CSBackupIsItemExcluded(CFURLRef item, Boolean *exclude_by_path) {
    if (exclude_by_path != nullptr) {
        *exclude_by_path = false;
    }
    char guest[PATH_MAX];
    size_t root;
    if (backup_path(item, guest, &root) != noErr) {
        return false;
    }
    Boolean directory = CFURLHasDirectoryPath(item);
    for (;;) {
        CFURLRef url = CFURLCreateFromFileSystemRepresentation(nullptr, (const UInt8 *)guest, (CFIndex)strlen(guest),
                                                               directory);
        if (url == nullptr) {
            return false;
        }
        CFTypeRef value = nullptr;
        Boolean excluded = CFURLCopyResourcePropertyForKey(url, kCFURLIsExcludedFromBackupKey, &value, nullptr) &&
                           value == kCFBooleanTrue;
        if (value != nullptr) {
            CFRelease(value);
        }
        CFRelease(url);
        if (excluded || guest[root] == '\0') {
            return excluded;
        }
        char *slash = strrchr(guest, '/');
        slash[slash == guest] = '\0';
        directory = true;
    }
}
