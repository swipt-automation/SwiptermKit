#import "store.h"

static NSString *preferenceName(NSString *name) {
    NSURL *url = [NSURL URLWithString:name];
    if (!url.scheme || !url.host) return name;
    NSString *identifier = NSBundle.mainBundle.bundleIdentifier;
    return identifier ? [NSString stringWithFormat:@"%@ (%@)", name, identifier] : name;
}

static NSArray *preferenceNames(NSString *name) {
    NSURLComponents *parts = [NSURLComponents componentsWithString:name];
    if (!parts.host) return @[name];
    parts.query = nil;
    NSMutableArray *names = [NSMutableArray array];
    NSURL *url = parts.URL;
    while (url) {
        [names addObject:preferenceName(url.absoluteString)];
        NSURL *parent = url.URLByDeletingLastPathComponent;
        if (parent.absoluteString.length >= url.absoluteString.length ||
            ![name hasPrefix:parent.absoluteString]) break;
        url = parent;
    }
    NSString *host = parts.host;
    NSRange dot;
    while ((dot = [host rangeOfString:@"."]).location != NSNotFound) {
        host = [host substringFromIndex:NSMaxRange(dot)];
        if (host.length) [names addObject:[@"*." stringByAppendingString:host]];
    }
    return names;
}

static NSMutableDictionary *preferenceAttributes(NSString *service, CSSM_KEYUSE usage) {
    FourCharCode type = 'iprf';
    NSMutableDictionary *attrs = [@{@"svce": [service dataUsingEncoding:NSUTF8StringEncoding],
                                     @"type": [NSData dataWithBytes:&type length:sizeof(type)]} mutableCopy];
    if (usage) attrs[@"scrp"] = [NSData dataWithBytes:&usage length:sizeof(usage)];
    return attrs;
}

SEC OSStatus SecIdentityCopyPreference(CFStringRef name, CSSM_KEYUSE usage, CFArrayRef issuers __unused, SecIdentityRef *out) {
    if (!name || !out) return errSecParam;
    for (NSString *service in preferenceNames(Obj(name))) {
        NSMutableArray *items = [NSMutableArray array];
        OSStatus status = itemSearch(NULL, kSecGenericPasswordItemClass, preferenceAttributes(service, usage), items);
        if (status == errSecItemNotFound) continue;
        if (status) return status;
        __block NSData *persistent;
        status = itemRead(items.firstObject, false, ^OSStatus(NSMutableDictionary *record) {
            persistent = record[@"attrs"][@"gena"];
            return persistent ? 0 : errSecItemNotFound;
        });
        if (status) continue;
        NSDictionary *query = @{Obj(kSecClass): Obj(kSecClassIdentity), Obj(kSecValuePersistentRef): persistent,
                                Obj(kSecReturnRef): @YES};
        CFTypeRef result = NULL;
        status = SecItemCopyMatching(Ref(CFDictionaryRef, query), &result);
        if (!status) {
            *out = (SecIdentityRef)result;
            return 0;
        }
    }
    return errSecItemNotFound;
}

SEC OSStatus SecIdentitySetPreference(SecIdentityRef identity, CFStringRef name, CSSM_KEYUSE usage) {
    if (!name || !CFStringGetLength(name)) return errSecParam;
    NSMutableDictionary *attrs = preferenceAttributes(preferenceName(Obj(name)), usage);
    NSMutableArray *items = [NSMutableArray array];
    OSStatus status = itemSearch(NULL, kSecGenericPasswordItemClass, attrs, items);
    if (status && status != errSecItemNotFound) return status;
    if (!identity) {
        for (id ref in items) {
            status = SecKeychainItemDelete(Ref(SecKeychainItemRef, ref));
            if (status) return status;
        }
        return 0;
    }

    SecCertificateRef cert = NULL;
    status = SecIdentityCopyCertificate(identity, &cert);
    if (status) return status;
    NSString *label = CFBridgingRelease(SecCertificateCopySubjectSummary(cert));
    CFDataRef persistent = NULL;
    status = SecKeychainItemCreatePersistentReference((SecKeychainItemRef)cert, &persistent);
    CFRelease(cert);
    if (status) return status;
    attrs[@"gena"] = CFBridgingRelease(persistent);
    attrs[@"labl"] = attrs[@"svce"];
    attrs[@"scrp"] = [NSData dataWithBytes:&usage length:sizeof(usage)];
    if (!label) return errSecDataTooLarge;
    if (usage) label = [label stringByAppendingFormat:@" [key usage 0x%X]", usage];
    attrs[@"acct"] = [[label stringByAppendingString:@" "] dataUsingEncoding:NSUTF8StringEncoding];
    if (items.count) {
        return itemRead(items.firstObject, true, ^OSStatus(NSMutableDictionary *record) {
            [record[@"attrs"] addEntriesFromDictionary:attrs];
            return 0;
        });
    }
    return itemAdd(keychainPath(NULL), kSecGenericPasswordItemClass, attrs, NSData.data, nil, NULL);
}
