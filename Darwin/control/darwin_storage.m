#import "darwin_storage.h"
#include <errno.h>

int darwin_storage_mount(darwin_container *container) {
    @autoreleasepool {
        NSString *root = [@(container->data_path) stringByAppendingString:ASSET_ROOT];
        int error = mkpath_np(root.fileSystemRepresentation, 0755);
        if (error && error != EEXIST) return error;
        // No clients or attached devices exist until the storage service starts.
        error = darwin_assets_recover(container);
        if (error) return error;
        darwin_mount_options options = {.flags = MNT_RDONLY | MNT_NOSUID, .file_flags = SF_RESTRICTED,
                                        .metadata = DARWIN_METADATA_XATTR};
        error = darwin_mount_add(container, root.fileSystemRepresentation, ASSET_ROOT.UTF8String, &options);
        return error;
    }
}

void darwin_storage_receive(client *peer, ipc_packet *packet) {
    @autoreleasepool {
        darwin_container *container = peer->server->container;
        darwin_slot *slot = darwin_member(container->registry, peer->pid);
        darwin_cred cred;
        int status = EPERM;
        NSData *response = nil;
        if (slot && darwin_slot_read(slot, peer->pid, &cred)) {
            NSData *data = [NSData dataWithBytesNoCopy:packet->data length:packet->header.size freeWhenDone:NO];
            NSDictionary *request = [NSPropertyListSerialization propertyListWithData:data options:0 format:NULL error:NULL];
            NSError *error = nil;
            id result = nil;
            if ([request isKindOfClass:NSDictionary.class] && [request[@"operation"] isKindOfClass:NSString.class]) {
                if ([request[@"operation"] hasPrefix:@"asset."]) {
                    result = darwin_asset_request(container, request, &cred, ^bool(uint64_t bytes) {
                        return ipc_send(peer->fd, &(ipc_packet){.header = {.kind = IPC_PROGRESS, .id = bytes}});
                    }, &error);
                } else {
                    if ([request[@"operation"] hasPrefix:@"component."]) {
                        @synchronized ((__bridge id)container->services->images) {
                            result = darwin_component_request(container, request, &cred, &error);
                        }
                    } else {
                        result = darwin_image_request(container, request, &cred, &error);
                    }
                }
            }
            if (result && error) {
                result = @{@"result":result, @"errorDomain":error.domain, @"errorCode":@(error.code),
                           @"errorDescription":error.localizedDescription};
            }
            if (result) {
                response = [NSPropertyListSerialization dataWithPropertyList:result format:NSPropertyListBinaryFormat_v1_0
                                                                    options:0 error:&error];
            }
            status = response ? 0 : [error.domain isEqual:NSPOSIXErrorDomain] ? (int)error.code : EIO;
            if (error) darwin_log("storage: %s\n", error.description.UTF8String);
        }
        ipc_packet reply = {.header = {.kind = IPC_STORAGE, .id = status, .size = (uint32_t)response.length},
                            .data = (uint8_t *)response.bytes};
        ipc_send(peer->fd, &reply);
    }
}
