#import "control/storage/storage.h"
#include "control/mount.h"
#include "shared/log.h"
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>

bool darwin_storage_string(id value) {
    return [value isKindOfClass:NSString.class] && [value length] &&
           strlen([value UTF8String]) == [value lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
}

bool darwin_storage_name(id value) {
    return darwin_storage_string(value) && ![value containsString:@"/"] && ![value isEqual:@"."] &&
           ![value isEqual:@".."];
}

int darwin_storage_space(NSString *path, uint64_t required, uint64_t *shortfall, NSError **error) {
    struct statfs fs;
    if (statfs(path.fileSystemRepresentation, &fs)) {
        return errno;
    }
    uint64_t available = fs.f_bavail * fs.f_bsize;
    if (shortfall) {
        *shortfall = required > available ? required - available : 0;
    }
    if (required <= available) {
        return 0;
    }
    if (error) {
        NSString *message = [NSString stringWithFormat:@"Insufficient space. Required %llu bytes, "
                                                        "available %llu bytes.",
                                                       required, available];
        *error = [NSError errorWithDomain:NSPOSIXErrorDomain
                                     code:ENOSPC
                                 userInfo:@{NSLocalizedDescriptionKey : message}];
    }
    return ENOSPC;
}

int darwin_storage_mount(darwin_container *container) {
    @autoreleasepool {
        NSString *root = [@(container->data_path) stringByAppendingString:ASSET_ROOT];
        int error = mkpath_np(root.fileSystemRepresentation, 0755);
        if (error && error != EEXIST) {
            return error;
        }
        error = darwin_assets_recover(container);
        if (error) {
            return error;
        }
        darwin_mount_options options = {
            .flags = MNT_RDONLY | MNT_NOSUID, .file_flags = SF_RESTRICTED, .metadata = DARWIN_METADATA_XATTR};
        return darwin_mount_add(container, root.fileSystemRepresentation, ASSET_ROOT.UTF8String, &options);
    }
}

static id perform(client *peer, NSDictionary *request, const darwin_cred *cred, NSError **error) {
    darwin_container *container = peer->server->container;
    NSString *operation = [request isKindOfClass:NSDictionary.class] ? request[@"operation"] : nil;
    if (![operation isKindOfClass:NSString.class]) {
        return nil;
    }
    if ([operation hasPrefix:@"asset."]) {
        return darwin_asset_request(
            container, request, cred,
            ^bool(uint64_t bytes) {
                return ipc_send(peer->fd, &(ipc_packet){.header = {.kind = IPC_PROGRESS, .id = bytes}});
            },
            error);
    }
    if ([operation hasPrefix:@"component."]) {
        @synchronized(storage_images(container)) {
            return darwin_component_request(container, request, cred, error);
        }
    }
    return darwin_image_request(container, request, cred, error);
}

static NSData *respond(client *peer, const ipc_packet *packet, const darwin_cred *cred, int *status) {
    NSData *data = [NSData dataWithBytesNoCopy:packet->data length:packet->header.size freeWhenDone:NO];
    NSDictionary *request = [NSPropertyListSerialization propertyListWithData:data options:0 format:NULL error:NULL];
    NSError *error = nil;
    id result = perform(peer, request, cred, &error);
    if (result && error) {
        result = @{
            @"result" : result,
            @"errorDomain" : error.domain,
            @"errorCode" : @(error.code),
            @"errorDescription" : error.localizedDescription
        };
    }
    NSData *response = result ? [NSPropertyListSerialization dataWithPropertyList:result
                                                                           format:NSPropertyListBinaryFormat_v1_0
                                                                          options:0
                                                                            error:&error]
                              : nil;
    *status = response ? 0 : [error.domain isEqual:NSPOSIXErrorDomain] ? (int)error.code : EIO;
    if (error) {
        darwin_log("storage: %s\n", error.description.UTF8String);
    }
    return response;
}

void darwin_storage_receive(client *peer, ipc_packet *packet) {
    @autoreleasepool {
        darwin_slot *slot = darwin_member(peer->server->container->registry, peer->pid);
        darwin_cred cred;
        int status = EPERM;
        NSData *response = nil;
        if (slot && darwin_slot_read(slot, peer->pid, &cred)) {
            response = respond(peer, packet, &cred, &status);
        }
        ipc_send(peer->fd, &(ipc_packet){
                               .header = {.kind = IPC_STORAGE, .id = status, .size = (uint32_t)response.length},
                               .data = (uint8_t *)response.bytes,
                           });
    }
}
