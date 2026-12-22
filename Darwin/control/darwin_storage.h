#pragma once
#import <Foundation/Foundation.h>
#include "darwin_server.h"

#define ASSET_ROOT @"/System/Library/AssetsV2"
#define ASSET_STATE @".swipterm-assets"

id darwin_asset_request(darwin_container *container, NSDictionary *request, const darwin_cred *cred,
                        bool (^progress)(uint64_t), NSError **error);
id darwin_component_request(darwin_container *container, NSDictionary *request, const darwin_cred *cred, NSError **error);
id darwin_image_request(darwin_container *container, NSDictionary *request, const darwin_cred *cred, NSError **error);
int darwin_storage_space(NSString *path, uint64_t required, uint64_t *shortfall, NSError **error);
int darwin_image_extract(darwin_container *container, NSString *source, NSString *volume,
                         int (^measured)(uint64_t, NSError **), NSError **error);
id darwin_image_mount(darwin_container *container, NSString *source, NSString *volume, NSString *path,
                      const darwin_cred *cred, NSError **error);
int darwin_assets_recover(darwin_container *container);
bool darwin_image_attached(darwin_container *container, NSString *volume);
NSDictionary *darwin_asset_record(darwin_container *container, NSString *receipt, NSString *asset, NSError **error);
NSData *darwin_component_digest(NSString *path, NSError **error);
NSDictionary *darwin_component_verify(NSString *data, NSError **error);
static inline id storage_failure(NSError **error, int code) {
    *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:code userInfo:nil];
    return nil;
}
NSDictionary *darwin_asset_catalog(NSData *data, NSString *type);
NSString *darwin_asset_identifier(NSDictionary *attributes);
int darwin_asset_extract(NSDictionary *record, NSString *archive, NSString *destination);
