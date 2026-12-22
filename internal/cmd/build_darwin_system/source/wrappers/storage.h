#pragma once
#import <Foundation/Foundation.h>
#import "swipterm.h"

int swipterm_storage_request(const void *, size_t, void (^)(uint64_t), void (^)(const void *, size_t));

static inline id storage_request(NSDictionary *request, void (^progress)(uint64_t), NSError **error) {
    NSData *data = [NSPropertyListSerialization dataWithPropertyList:request format:NSPropertyListBinaryFormat_v1_0
                                                           options:0 error:error];
    if (!data) return nil;
    __block id value;
    int status = swipterm_storage_request(data.bytes, data.length, progress, ^(const void *bytes, size_t size) {
        value = [NSPropertyListSerialization propertyListWithData:[NSData dataWithBytes:bytes length:size]
                                                         options:0 format:NULL error:NULL];
    });
    if (status && error) *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:status userInfo:nil];
    if ([value isKindOfClass:NSDictionary.class] && [value[@"errorDomain"] isKindOfClass:NSString.class]) {
        if (error) *error = [NSError errorWithDomain:value[@"errorDomain"] code:[value[@"errorCode"] integerValue]
                                            userInfo:@{NSLocalizedDescriptionKey:value[@"errorDescription"]}];
        return value[@"result"];
    }
    return value;
}
