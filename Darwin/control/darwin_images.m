#import "darwin_storage.h"
#include "darwin_namespace.h"
#include <crt_externs.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/clonefile.h>
#include <sys/wait.h>
#include <unistd.h>

@interface SwiptermImage : NSObject
@property(copy) NSString *source;
@property(copy) NSString *volume;
@property uid_t owner;
@property dev_t device;
@property bool temporary;
@end

@implementation SwiptermImage
@end

void darwin_images_start(darwin_services *server) {
    server->images = (__bridge_retained void *)[NSMutableDictionary dictionary];
}

static NSString *mount_point(darwin_container *container, dev_t device) {
    darwin_mounts *mounts = darwin_mounts_acquire(container);
    NSString *path = nil;
    for (size_t i = 0; i < mounts->count; ++i) {
        darwin_mount *mount = mounts->entries[i];
        if (mount->device == device) {
            path = @(mount->guest);
            break;
        }
    }
    darwin_mounts_release(mounts);
    return path;
}

void darwin_images_stop(darwin_services *server) {
    @autoreleasepool {
        NSDictionary *images = CFBridgingRelease(server->images);
        for (SwiptermImage *image in images.allValues) {
            NSString *path = mount_point(server->container, image.device);
            if (path) swipterm_darwin_unmount(server->container, path.fileSystemRepresentation);
        }
    }
}

static int archive_tool(darwin_container *container, NSString *source, NSString *volume, uint64_t *size) {
    NSString *tool = [@(container->runner_path).stringByDeletingLastPathComponent stringByAppendingPathComponent:@"7zz"];
    NSString *output = volume ? [@"-o" stringByAppendingString:volume] : @"-slt";
    char *argv[] = {(char *)tool.fileSystemRepresentation, volume ? "x" : "l", "-bsp0", volume ? "-bso0" : "-ba",
                    "-p-", "-y", (char *)output.fileSystemRepresentation, (char *)source.fileSystemRepresentation, NULL};
    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    int pipefd[2] = {-1, -1};
    int result = 0;
    if (size) {
        if (pipe(pipefd)) result = errno;
        if (!result) result = posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
    }
    pid_t child;
    if (!result) result = posix_spawn(&child, argv[0], &actions, &attributes, argv, *_NSGetEnviron());
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    if (size && !result) {
        close(pipefd[1]);
        FILE *reader = fdopen(pipefd[0], "r");
        if (reader) {
            char line[4096];
            while (fgets(line, sizeof(line), reader)) {
                if (!strncmp(line, "Size = ", 7)) {
                    uint64_t length = strtoull(line + 7, NULL, 10);
                    if (__builtin_add_overflow(*size, length, size)) result = EFBIG;
                }
            }
            if (ferror(reader)) result = EIO;
            fclose(reader);
        } else {
            result = errno;
            close(pipefd[0]);
        }
    } else if (result) {
        if (size && pipefd[0] >= 0) {
            close(pipefd[0]);
            close(pipefd[1]);
        }
        return result;
    }
    int status;
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) return errno;
    }
    return result ?: (status ? EIO : 0);
}

int darwin_image_extract(darwin_container *container, NSString *source, NSString *volume) {
    uint64_t size = 0;
    int code = archive_tool(container, source, nil, &size);
    if (code) return code;
    struct statfs fs;
    if (statfs(volume.stringByDeletingLastPathComponent.fileSystemRepresentation, &fs)) return errno;
    if (size > fs.f_bavail * fs.f_bsize) return ENOSPC;
    code = archive_tool(container, source, volume, NULL);
    if (code) return code;
    NSFileManager *manager = NSFileManager.defaultManager;
    NSArray *paths = [manager subpathsOfDirectoryAtPath:volume error:NULL];
    if (!paths.count) return EINVAL;
    NSString *prefix = [volume stringByAppendingString:@"/"];
    for (NSString *relative in paths) {
        NSString *path = [volume stringByAppendingPathComponent:relative];
        struct stat info;
        if (lstat(path.fileSystemRepresentation, &info)) return errno;
        if (S_ISLNK(info.st_mode)) {
            NSString *link = [manager destinationOfSymbolicLinkAtPath:path error:NULL];
            char target[PATH_MAX];
            if (!link || link.isAbsolutePath || !realpath(path.fileSystemRepresentation, target) ||
                ![@(target) hasPrefix:prefix]) return EINVAL;
        } else if (!S_ISREG(info.st_mode) && !S_ISDIR(info.st_mode)) {
            return EINVAL;
        }
    }
    return 0;
}

static SwiptermImage *attach(darwin_container *container, NSString *source, NSString *volume, uid_t owner) {
    SwiptermImage *image = [SwiptermImage new];
    image.source = source;
    image.volume = volume;
    image.owner = owner;
    image.device = darwin_mount_allocate_device(container);
    return image;
}

static int mount_image(darwin_container *container, SwiptermImage *image, NSString *path) {
    darwin_mount_options options = {.flags = MNT_RDONLY | MNT_NOSUID, .metadata = DARWIN_METADATA_NONE,
                                    .removable = true, .owner = image.owner, .device = image.device};
    return darwin_mount_add(container, image.volume.fileSystemRepresentation, path.fileSystemRepresentation, &options);
}

id darwin_image_mount(darwin_container *container, NSString *source, NSString *volume, NSString *path,
                      const darwin_cred *cred, NSError **error) {
    NSMutableDictionary *images = (__bridge id)container->services->images;
    @synchronized(images) {
        SwiptermImage *image = images[source];
        if (image && ![image.volume isEqual:volume]) return storage_failure(error, EBUSY);
        NSString *current = image ? mount_point(container, image.device) : nil;
        if (current) return current;
        if (!image) image = attach(container, source, volume, cred->uid);
        int code = mount_image(container, image, path);
        if (code) return storage_failure(error, code);
        images[source] = image;
        return mount_point(container, image.device);
    }
}

static SwiptermImage *attach_file(darwin_container *container, NSString *source, const darwin_cred *cred, NSError **error) {
    DARWIN_NODE(node);
    if (!darwin_namespace_resolve(container, source.fileSystemRepresentation, true, &node)) return storage_failure(error, errno);
    if (!node.exists) return storage_failure(error, ENOENT);
    if (!S_ISREG(node.host.st_mode)) return storage_failure(error, EINVAL);
    darwin_attr attributes;
    darwin_meta_get(node.mount, -1, node.rel, &node.host, &attributes);
    if (!darwin_cred_permits(cred, &attributes, R_OK, true)) return storage_failure(error, EACCES);
    NSString *root = [@(container->run_path) stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
    NSString *copy = [root stringByAppendingPathComponent:@"Image.dmg"];
    NSString *volume = [root stringByAppendingPathComponent:@"Volume"];
    if (mkdir(root.fileSystemRepresentation, 0700)) return storage_failure(error, errno);
    int fd = openat(node.mount->fd, node.rel, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    int code = fd < 0 ? errno : 0;
    if (fd >= 0) {
        struct stat info;
        if (fstat(fd, &info) || info.st_ino != node.host.st_ino || info.st_dev != node.host.st_dev) code = ESTALE;
        if (!code && fclonefileat(fd, AT_FDCWD, copy.fileSystemRepresentation, 0)) code = errno;
        close(fd);
    }
    if (!code) code = darwin_image_extract(container, copy, volume);
    if (code) {
        [NSFileManager.defaultManager removeItemAtPath:root error:NULL];
        return storage_failure(error, code);
    }
    SwiptermImage *image = attach(container, source, volume, cred->uid);
    image.temporary = true;
    return image;
}

id darwin_image_request(darwin_container *container, NSDictionary *request, const darwin_cred *cred, NSError **error) {
    NSString *op = request[@"operation"];
    NSMutableDictionary *images = (__bridge id)container->services->images;
    @synchronized(images) {
        if ([op isEqual:@"images"]) {
            NSMutableArray *result = [NSMutableArray array];
            for (SwiptermImage *image in images.allValues) {
                NSMutableDictionary *entry = [@{@"source":image.source, @"device":@(image.device)} mutableCopy];
                entry[@"mount"] = mount_point(container, image.device);
                [result addObject:entry];
            }
            return result;
        }
        NSString *source = request[@"source"];
        if (![source isKindOfClass:NSString.class] || !source.isAbsolutePath) return storage_failure(error, EINVAL);
        SwiptermImage *image = images[source];
        if ([op isEqual:@"attach"]) {
            if (!image) {
                image = attach_file(container, source, cred, error);
                if (!image) return nil;
                images[source] = image;
            }
            return @(image.device);
        }
        if (!image) return storage_failure(error, ENODEV);
        if (cred->uid && cred->uid != image.owner) return storage_failure(error, EPERM);
        NSString *current = mount_point(container, image.device);
        if ([op isEqual:@"mount"]) {
            if (current) return storage_failure(error, EBUSY);
            NSString *path = request[@"mount"];
            if (![path isKindOfClass:NSString.class] || !path.isAbsolutePath) return storage_failure(error, EINVAL);
            DARWIN_NODE(node);
            if (!darwin_namespace_resolve(container, path.fileSystemRepresentation, false, &node)) return storage_failure(error, errno);
            if (!node.exists || !S_ISDIR(node.host.st_mode)) return storage_failure(error, ENOTDIR);
            darwin_attr attributes;
            darwin_meta_get(node.mount, -1, node.rel, &node.host, &attributes);
            if (cred->uid && cred->uid != attributes.uid) return storage_failure(error, EPERM);
            int code = mount_image(container, image, path);
            return code ? storage_failure(error, code) : mount_point(container, image.device);
        }
        if ([op isEqual:@"eject"]) {
            if (current) return storage_failure(error, EBUSY);
            if (image.temporary && ![NSFileManager.defaultManager removeItemAtPath:image.volume.stringByDeletingLastPathComponent
                                                                             error:error]) return nil;
            [images removeObjectForKey:source];
            return @YES;
        }
        return storage_failure(error, ENOTSUP);
    }
}
