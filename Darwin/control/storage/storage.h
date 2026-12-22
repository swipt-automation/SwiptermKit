#pragma once
#import <Foundation/Foundation.h>
#include "control/server.h"
#include "shared/credentials.h"

#define ASSET_ROOT @"/System/Library/AssetsV2"
#define ASSET_STATE @".swipterm-assets"

// The download results of MobileAsset.
typedef NS_ENUM(NSInteger, asset_status) {
    ASSET_OK = 0,
    ASSET_FAILED = 3,
    ASSET_IO_ERROR = 4,
    ASSET_BAD_CATALOG = 5,
    ASSET_PUBLISH_FAILED = 7,
    ASSET_BAD_REQUEST = 22,
    ASSET_BAD_FORMAT = 23,
    ASSET_INCOMPLETE = 32,
    ASSET_NOT_IN_CATALOG = 36,
    ASSET_NO_SPACE = 37,
    ASSET_CORRUPT = 46,
    ASSET_NETWORK_ERROR = 47,
    ASSET_CANCELLED = 48,
    ASSET_BAD_URL = 49,
    ASSET_BAD_RESPONSE = 50,
    ASSET_TIMED_OUT = 51,
    ASSET_NO_HOST = 59,
    ASSET_NO_CONNECTION = 60,
    ASSET_CONNECTION_LOST = 61,
    ASSET_OFFLINE = 65,
    ASSET_NO_KEY = 84,
    ASSET_BAD_ARCHIVE = 85,
    ASSET_EXTRACT_FAILED = 87,
    // The result of cancelling or purging what is not there.
    ASSET_ABSENT = 3,
};

static inline id storage_failure(NSError **error, int code) {
    *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:code userInfo:nil];
    return nil;
}

static inline NSMutableDictionary *storage_images(darwin_container *container) {
    return (__bridge id)container->services->images;
}

bool darwin_storage_string(id value);
bool darwin_storage_name(id value);
int darwin_storage_space(NSString *path, uint64_t required, uint64_t *shortfall, NSError **error);

id darwin_image_request(darwin_container *container, NSDictionary *request, const darwin_cred *cred, NSError **error);
int darwin_image_extract(darwin_container *container, NSString *source, NSString *volume,
                         int (^measured)(uint64_t, NSError **), NSError **error);
id darwin_image_mount(darwin_container *container, NSString *source, NSString *volume, NSString *path,
                      const darwin_cred *cred, NSError **error);
bool darwin_image_attached(darwin_container *container, NSString *volume);

id darwin_component_request(darwin_container *container, NSDictionary *request, const darwin_cred *cred,
                            NSError **error);
NSData *darwin_component_digest(NSString *path, NSError **error);
NSDictionary *darwin_component_verify(NSString *data, NSError **error);

id darwin_asset_request(darwin_container *container, NSDictionary *request, const darwin_cred *cred,
                        bool (^progress)(uint64_t), NSError **error);
int darwin_assets_recover(darwin_container *container);
NSDictionary *darwin_asset_record(darwin_container *container, NSString *receipt, NSString *asset, NSError **error);
NSDictionary *darwin_asset_catalog(NSData *data, NSString *type);
NSString *darwin_asset_identifier(NSDictionary *attributes);
asset_status darwin_asset_extract(NSDictionary *record, NSString *archive, NSString *destination);

asset_status darwin_catalog_fetch(darwin_services *server, NSString *type, NSDictionary *request, NSString *path,
                                  NSString *original, NSError **error);
asset_status darwin_asset_transfer(darwin_services *server, NSDictionary *record, NSString *path, NSDictionary *network,
                                   bool (^progress)(uint64_t), NSError **error);
bool darwin_transfer_cancel(darwin_services *server, NSString *path);
