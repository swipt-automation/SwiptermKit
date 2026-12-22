#import "control/storage/storage.h"
#include "control/mount.h"
#include "shared/metadata.h"
#include "shared/namespace.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/clonefile.h>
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

void darwin_storage_start(darwin_services *server) {
    server->transfers = (__bridge_retained void *)[NSMutableDictionary dictionary];
    server->images = (__bridge_retained void *)[NSMutableDictionary dictionary];
}

bool darwin_image_attached(darwin_container *container, NSString *volume) {
    NSDictionary *images = storage_images(container);
    @synchronized(images) {
        for (SwiptermImage *image in images.allValues) {
            if ([volume isEqual:image.volume]) {
                return true;
            }
        }
        return false;
    }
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

void darwin_storage_stop(darwin_services *server) {
    @autoreleasepool {
        CFRelease(server->transfers);
        NSDictionary *images = CFBridgingRelease(server->images);
        for (SwiptermImage *image in images.allValues) {
            NSString *path = mount_point(server->container, image.device);
            if (path) {
                swipterm_darwin_unmount(server->container, path.fileSystemRepresentation);
            }
        }
    }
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
    darwin_mount_options options = {.flags = MNT_RDONLY | MNT_NOSUID,
                                    .metadata = DARWIN_METADATA_NONE,
                                    .removable = true,
                                    .owner = image.owner,
                                    .device = image.device};
    return darwin_mount_add(container, image.volume.fileSystemRepresentation, path.fileSystemRepresentation, &options);
}

id darwin_image_mount(darwin_container *container, NSString *source, NSString *volume, NSString *path,
                      const darwin_cred *cred, NSError **error) {
    NSMutableDictionary *images = storage_images(container);
    @synchronized(images) {
        SwiptermImage *image = images[source];
        if (image && ![image.volume isEqual:volume]) {
            return storage_failure(error, EBUSY);
        }
        NSString *current = image ? mount_point(container, image.device) : nil;
        if (current) {
            return current;
        }
        if (!image) {
            image = attach(container, source, volume, cred->uid);
        }
        int code = mount_image(container, image, path);
        if (code) {
            return storage_failure(error, code);
        }
        images[source] = image;
        return mount_point(container, image.device);
    }
}

static SwiptermImage *attach_file(darwin_container *container, NSString *source, const darwin_cred *cred,
                                  NSError **error) {
    DARWIN_NODE(node);
    if (!darwin_namespace_resolve(container, source.fileSystemRepresentation, true, &node)) {
        return storage_failure(error, errno);
    }
    if (!node.exists) {
        return storage_failure(error, ENOENT);
    }
    if (!S_ISREG(node.host.st_mode)) {
        return storage_failure(error, EINVAL);
    }
    darwin_attr attributes;
    darwin_meta_get(node.mount, -1, node.rel, &node.host, &attributes);
    if (!darwin_cred_permits(cred, &attributes, R_OK, true)) {
        return storage_failure(error, EACCES);
    }
    NSString *root = [@(container->run_path) stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
    NSString *copy = [root stringByAppendingPathComponent:@"Image.dmg"];
    NSString *volume = [root stringByAppendingPathComponent:@"Volume"];
    if (mkdir(root.fileSystemRepresentation, 0700)) {
        return storage_failure(error, errno);
    }
    int fd = openat(node.mount->fd, node.rel, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    int code = fd < 0 ? errno : 0;
    if (fd >= 0) {
        struct stat info;
        if (fstat(fd, &info) || info.st_ino != node.host.st_ino || info.st_dev != node.host.st_dev) {
            code = ESTALE;
        }
        if (!code && fclonefileat(fd, AT_FDCWD, copy.fileSystemRepresentation, 0)) {
            code = errno;
        }
        close(fd);
    }
    if (!code) {
        code = darwin_image_extract(container, copy, volume, nil, error);
    }
    if (code) {
        [NSFileManager.defaultManager removeItemAtPath:root error:NULL];
        if (!*error) {
            storage_failure(error, code);
        }
        return nil;
    }
    SwiptermImage *image = attach(container, source, volume, cred->uid);
    image.temporary = true;
    return image;
}

id darwin_image_request(darwin_container *container, NSDictionary *request, const darwin_cred *cred, NSError **error) {
    NSString *op = request[@"operation"];
    NSMutableDictionary *images = storage_images(container);
    @synchronized(images) {
        if ([op isEqual:@"images"]) {
            NSMutableArray *result = [NSMutableArray array];
            for (SwiptermImage *image in images.allValues) {
                NSMutableDictionary *entry = [@{@"source" : image.source, @"device" : @(image.device)} mutableCopy];
                entry[@"mount"] = mount_point(container, image.device);
                [result addObject:entry];
            }
            return result;
        }
        NSString *source = request[@"source"];
        if (![source isKindOfClass:NSString.class] || !source.isAbsolutePath) {
            return storage_failure(error, EINVAL);
        }
        SwiptermImage *image = images[source];
        if ([op isEqual:@"attach"]) {
            if (!image) {
                image = attach_file(container, source, cred, error);
                if (!image) {
                    return nil;
                }
                images[source] = image;
            }
            return @(image.device);
        }
        if (!image || (request[@"device"] && ![request[@"device"] isEqual:@(image.device)])) {
            return storage_failure(error, ENODEV);
        }
        if (cred->uid && cred->uid != image.owner) {
            return storage_failure(error, EPERM);
        }
        NSString *current = mount_point(container, image.device);
        if ([op isEqual:@"mount"]) {
            if (request[@"deadline"] && [request[@"deadline"] doubleValue] <= NSDate.timeIntervalSinceReferenceDate) {
                return storage_failure(error, ETIMEDOUT);
            }
            if (current) {
                return storage_failure(error, EBUSY);
            }
            NSString *path = request[@"mount"];
            if (![path isKindOfClass:NSString.class] || !path.isAbsolutePath) {
                return storage_failure(error, EINVAL);
            }
            DARWIN_NODE(node);
            if (!darwin_namespace_resolve(container, path.fileSystemRepresentation, false, &node)) {
                return storage_failure(error, errno);
            }
            if (!node.exists) {
                return storage_failure(error, ENOENT);
            }
            if (!S_ISDIR(node.host.st_mode)) {
                return storage_failure(error, ENOTDIR);
            }
            darwin_attr attributes;
            darwin_meta_get(node.mount, -1, node.rel, &node.host, &attributes);
            if (cred->uid && cred->uid != attributes.uid) {
                return storage_failure(error, EPERM);
            }
            int code = mount_image(container, image, path);
            return code ? storage_failure(error, code) : mount_point(container, image.device);
        }
        if ([op isEqual:@"unmount"] || ([op isEqual:@"eject"] && current && [request[@"unmount"] boolValue])) {
            if (!current || (request[@"mount"] && ![current isEqual:request[@"mount"]])) {
                return storage_failure(error, EINVAL);
            }
            pid_t busy = 0;
            int code = darwin_unmount_device(container, image.device, cred->uid, [request[@"force"] boolValue], &busy);
            if (code == EBUSY && busy) {
                *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:code userInfo:nil];
                return @{@"busy" : @(busy)};
            }
            if (code) {
                return storage_failure(error, code);
            }
            if ([op isEqual:@"unmount"]) {
                return @YES;
            }
            current = nil;
        }
        if ([op isEqual:@"eject"]) {
            if (current) {
                return storage_failure(error, EBUSY);
            }
            NSString *root = image.volume.stringByDeletingLastPathComponent;
            if (image.temporary && ![NSFileManager.defaultManager removeItemAtPath:root error:error]) {
                return nil;
            }
            [images removeObjectForKey:source];
            return @YES;
        }
        return storage_failure(error, ENOTSUP);
    }
}
